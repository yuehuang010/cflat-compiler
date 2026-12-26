#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/Support/xxhash.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Dominators.h>
#include <llvm/ADT/SCCIterator.h>
#include <llvm/IR/CFG.h>
#include <unordered_set>
#include <limits>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/ValueTracking.h>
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
#include <llvm/ADT/SmallVector.h>
#pragma warning(pop)
#include <antlr4-runtime.h>

#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "CppStructName.h"
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <cstdint>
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

// ---- Definitions moved out of LLVMBackend.h (OwnershipTemps) ----

void LLVMBackend::SetTargetLongWidth(bool targetWindows, int platformBits,
                                     bool targetArm64, bool targetMacOS)
{
        longBits_ = (targetWindows || platformBits == 32) ? 32 : 64;
        wcharBits_ = targetWindows ? 16 : 32;
        // Windows wchar_t is unsigned 16-bit; Linux aarch64 wchar_t is unsigned 32-bit;
        // Linux x86-64 and macOS arm64 use signed 32-bit wchar_t.
        wcharSigned_ = !targetWindows && (!targetArm64 || targetMacOS);
    }

void LLVMBackend::AddVectorizeLoopInfo(const VectorizeLoopInfo& info)
{ vectorizeLoops_.push_back(info); }

int LLVMBackend::ArrayViewBufferFieldIndex(const std::string& typeName)
{
        if (typeName.empty()) return -1;
        const auto& ds = GetDataStructure(typeName);
        for (int i = 0; i < (int)ds.StructFields.size(); ++i)
            if (ds.StructFields[i].VariableName == "_ptr" && ds.StructFields[i].IsArrayView)
                return i;
        return -1;
    }

bool LLVMBackend::ArrayViewElementOwnsNothing(const TypeAndValue& elemField)
{
        if (elemField.IsInterface) return false;
        return !IsOwningValueOrClosureType(elemField.TypeName);
    }

void LLVMBackend::NoteVectorizeSpanAccessor(int loopLine, const std::string& accessor,
                                   const std::string& receiver, int line, int col)
{
        for (auto& vi : vectorizeLoops_)
            if (vi.line == loopLine && !vi.hasSpanAccessor)
            {
                vi.hasSpanAccessor = true;
                vi.spanAccessor = accessor;
                vi.spanReceiver = receiver;
                vi.spanLine = line;
                vi.spanCol = col;
                return;
            }
    }

void LLVMBackend::RegisterInterfaceBox(const InterfaceBoxRecord& record)
{
        if (record.FatValue == nullptr) return;
        for (auto& entry : interfaceBoxRecords_)
            if (entry.FatValue == record.FatValue
                && entry.DataPointer == record.DataPointer
                && entry.Source == record.Source)
            {
                entry = record;
                return;
        }
        interfaceBoxRecords_.push_back(record);
    }

const LLVMBackend::InterfaceBoxRecord* LLVMBackend::FindInterfaceBoxByFatValue(const llvm::Value* value) const
{
        for (const auto& entry : interfaceBoxRecords_)
            if (entry.FatValue == value) return &entry;
        return nullptr;
    }

const LLVMBackend::InterfaceBoxRecord* LLVMBackend::FindInterfaceBoxByDataPointer(const llvm::Value* value,
                                                            InterfaceBoxSource source) const
{
        for (const auto& entry : interfaceBoxRecords_)
            if (entry.DataPointer == value && entry.Source == source) return &entry;
        return nullptr;
    }

void LLVMBackend::RegisterNullCoalesceJoin(llvm::Value* joined, std::vector<NullCoalesceJoinArm> arms)
{
        if (joined == nullptr || arms.empty()) return;
        for (auto& entry : nullCoalesceJoins_)
            if (entry.Joined == joined) { entry.Arms = std::move(arms); return; }
        nullCoalesceJoins_.push_back({ joined, std::move(arms) });
    }

void LLVMBackend::RegisterAliasValue(llvm::Value* value)
{
        if (value == nullptr) return;
        if (std::find(aliasValues_.begin(), aliasValues_.end(), value) == aliasValues_.end())
            aliasValues_.push_back(value);
    }

bool LLVMBackend::IsAliasValue(const llvm::Value* value) const
{
        return value != nullptr
            && std::find(aliasValues_.begin(), aliasValues_.end(), value) != aliasValues_.end();
    }

bool LLVMBackend::IsCoreUniqueReleaseResult(const llvm::Value* value) const
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
        const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        const FunctionSymbol* sym = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
        return sym != nullptr && sym->IsMethod && sym->SourceName == "release"
            && !sym->Parameters.empty() && IsCoreUniqueType(sym->Parameters.front().TypeName);
    }

const LLVMBackend::FunctionSymbol* LLVMBackend::CoreUniqueMethod(const llvm::CallBase* call) const
{
        const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        const auto* sym = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
        return sym != nullptr && sym->IsMethod && !sym->Parameters.empty()
            && IsCoreUniqueType(sym->Parameters.front().TypeName) ? sym : nullptr;
}

LLVMBackend::ReceiverEffect LLVMBackend::CallReceiverEffect(const llvm::CallBase* call) const
{
        const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        if (callee == nullptr || call->arg_size() == 0) return {};
        auto objectOf = [&](const std::string& name) -> llvm::Type* {
            auto it = dataStructures.find(name);
            return it != dataStructures.end() ? it->second.StructType : nullptr;
        };
        if (const auto* sym = CoreUniqueMethod(call))
            return { objectOf(sym->Parameters.front().TypeName), sym->SourceName != "get" && sym->SourceName != "valid"
                && sym->SourceName != "operator!" && sym->SourceName != "operator->" };
        for (const auto& [name, destructor] : fullDestructorCache_)
            if (destructor == callee) return { objectOf(name), true };
        for (const auto& [name, data] : dataStructures)
            if (data.Destructor == callee) return { data.StructType, true };
        return {};
    }

std::optional<bool> LLVMBackend::CoreUniqueNullTest(const llvm::CallBase* call) const
{
        const auto* sym = CoreUniqueMethod(call);
        if (sym != nullptr && sym->SourceName == "valid") return true;
        if (sym != nullptr && sym->SourceName == "operator!") return false;
        return std::nullopt;
    }

bool LLVMBackend::IsCoreUniqueGet(const llvm::CallBase* call) const
{
        const auto* sym = CoreUniqueMethod(call);
        return sym != nullptr && sym->SourceName == "get";
    }

bool LLVMBackend::IsDestructorCall(const llvm::CallBase* call) const
{
        const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        if (callee == nullptr) return false;
        for (const auto& [name, destructor] : fullDestructorCache_)
            if (destructor == callee) return true;
        return std::ranges::any_of(dataStructures,
            [&](const auto& entry) { return entry.second.Destructor == callee; });
    }

bool LLVMBackend::IsCxxReferenceAliasArm(const llvm::Value* value) const
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
        if (call == nullptr || !IsAliasValue(call)) return false;
        const FunctionSymbol* sym = call->getCalledFunction() != nullptr
            ? FindSymbolForFunction(call->getCalledFunction()) : nullptr;
        if (sym == nullptr || !sym->IsCxx || !sym->ReturnType.IsAlias || sym->ReturnType.Pointer)
            return false;
        // A constant argument is safe only if its parameter cannot reach other storage
        // (pointer-to-pointer or reference-to-pointer can); a loaded pointer keeps the alias.
        if (sym->Parameters.size() != call->arg_size()) return false;
        for (unsigned i = 0; i < call->arg_size(); ++i)
        {
            const TypeAndValue& param = sym->Parameters[i];
            if (!llvm::isa<llvm::Constant>(call->getArgOperand(i))
                || param.IsCxxRefToPointer || param.PointerDepth > 1) return false;
        }
        return true;
    }

bool LLVMBackend::IsAliasTransferResult(const llvm::Value* value) const
{
        return value != nullptr
            && std::find(aliasTransferResults_.begin(), aliasTransferResults_.end(), value)
                != aliasTransferResults_.end();
    }

void LLVMBackend::PropagateAliasValue(llvm::Value* trueValue, llvm::Value* falseValue,
                                      llvm::Value* joined)
{
        if (joined != nullptr && (IsAliasValue(trueValue) || IsAliasValue(falseValue)))
            RegisterAliasValue(joined);
    }

void LLVMBackend::RegisterTempSubscriptValue(llvm::Value* value)
{
    if (value != nullptr && !IsTempSubscriptValue(value)) tempSubscriptValues_.emplace_back(value);
}

bool LLVMBackend::IsTempSubscriptValue(const llvm::Value* value) const
{
    if (value == nullptr) return false;
    for (const llvm::WeakVH& known : tempSubscriptValues_)
        if (static_cast<llvm::Value*>(known) == value) return true;
    return false;
}

void LLVMBackend::RegisterTempFieldValue(llvm::Value* value)
{
        if (value == nullptr) return;
        if (std::find(tempFieldValues_.begin(), tempFieldValues_.end(), value) == tempFieldValues_.end())
            tempFieldValues_.push_back(value);
    }

bool LLVMBackend::IsTempFieldValue(const llvm::Value* value) const
{
        return value != nullptr
            && std::find(tempFieldValues_.begin(), tempFieldValues_.end(), value) != tempFieldValues_.end();
    }

void LLVMBackend::PropagateTempFieldValue(llvm::Value* trueValue, llvm::Value* falseValue,
                                          llvm::Value* joined)
{
        if (joined != nullptr && (IsTempFieldValue(trueValue) || IsTempFieldValue(falseValue)))
            RegisterTempFieldValue(joined);
}

void LLVMBackend::RegisterBondedValue(llvm::Value* value, const std::vector<std::string>& sources)
{
        if (value == nullptr || sources.empty()) return;
        auto& recorded = bondedValues_[value];
        for (const auto& source : sources)
            if (std::find(recorded.begin(), recorded.end(), source) == recorded.end())
                recorded.push_back(source);
}

const std::vector<std::string>* LLVMBackend::FindBondedValue(const llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        auto it = bondedValues_.find(value);
        return it == bondedValues_.end() ? nullptr : &it->second;
}

void LLVMBackend::PropagateBondedValue(llvm::Value* trueValue, llvm::Value* falseValue,
                                       llvm::Value* joined)
{
        if (joined == nullptr) return;
        if (const auto* sources = FindBondedValue(trueValue)) RegisterBondedValue(joined, *sources);
        if (const auto* sources = FindBondedValue(falseValue)) RegisterBondedValue(joined, *sources);
}

const LLVMBackend::NullCoalesceJoin* LLVMBackend::FindNullCoalesceJoin(const llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& entry : nullCoalesceJoins_)
            if (entry.Joined == value) return &entry;
        return nullptr;
    }

void LLVMBackend::MarkNullCoalesceJoinMovedOut(const llvm::Value* joined)
{
        for (auto& entry : nullCoalesceJoins_)
            if (entry.Joined == joined) { entry.MovedOutToOwner = true; return; }
    }

void LLVMBackend::AttachNullCoalesceFallback(llvm::Value* joined, const NullCoalesceFallback& fallback)
{
        if (joined == nullptr || fallback.Slot == nullptr) return;
        for (auto& entry : nullCoalesceJoins_)
            if (entry.Joined == joined) { entry.Fallback = fallback; return; }
    }

void LLVMBackend::MarkCoalesceArmsOwned(const llvm::Value* joined, bool leftIsOwningLocal)
{
        for (auto& entry : nullCoalesceJoins_)
            if (entry.Joined == joined)
            {
                entry.ArmsOwned = true;
                entry.LeftIsOwningLocal = leftIsOwningLocal;
                return;
            }
    }

bool LLVMBackend::BindNullCoalesceFallbackOwner(llvm::Value* joined, llvm::AllocaInst* declSlot,
                                                const TypeAndValue& declType)
{
        if (joined == nullptr || declSlot == nullptr || stackNamedVariable.empty() || builder == nullptr
            || !IsInsertBlockLive()) return false;
        const NullCoalesceJoin* join = FindNullCoalesceJoin(joined);
        if (join == nullptr || join->Fallback.Slot == nullptr) return false;
        const NullCoalesceFallback& fallback = join->Fallback;
        llvm::Function* fn = builder->GetInsertBlock()->getParent();
        if (fallback.Slot->getFunction() != fn || declSlot->getFunction() != fn) return false;
        if (fallback.TypeName != declType.TypeName) return false;
        // The hidden owner is a plain owning pointer local of the declaration's scope: scope-exit
        // cleanup frees its slot (null-skipped) behind the runtime flag, exactly like `T* p = new T`.
        const std::string name = "$coalesce" + std::to_string(nextDeclSequence);
        NamedVariable& owner = GetOrCreateStackVariable(name);
        owner.Storage = fallback.Slot;
        owner.BaseType = fallback.Slot->getAllocatedType();
        owner.TypeAndValue = declType;
        owner.TypeAndValue.VariableName = name;
        owner.IsOwning = true;
        owner.IsNewAllocated = true;
        owner.AllocAlignment = fallback.AllocAlign;
        owner.RawArrayLengthStorage = fallback.CountSlot;
        owner.DeclarationBlock = builder->GetInsertBlock();
        owner.DeclarationScopeDepth = stackNamedVariable.size();
        // Stored false at entry (no release) until ResolveOwnedReleaseGates proves no copy escapes.
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, name + ".owns");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        owner.OwnFlag = gateSlot;
        owner.OwnFlagActive = true;
        fallbackOwnerGates_.push_back({ declSlot, init, fallback.Slot });
        return true;
    }

void LLVMBackend::BindNullCoalesceFallbackAssignment(llvm::Value* joined, llvm::AllocaInst* destSlot,
                                                     const TypeAndValue& destType)
{
        if (joined == nullptr || destSlot == nullptr || builder == nullptr || !IsInsertBlockLive()) return;
        const NullCoalesceJoin* join = FindNullCoalesceJoin(joined);
        if (join == nullptr || join->Fallback.Slot == nullptr) return;
        const NullCoalesceFallback& fallback = join->Fallback;
        llvm::Function* fn = builder->GetInsertBlock()->getParent();
        if (fallback.Slot->getFunction() != fn || destSlot->getFunction() != fn
            || fallback.TypeName != destType.TypeName) return;
        // q must be a plain local of this function (not a parameter), declared in a known block.
        size_t frameIndex = SIZE_MAX;
        const NamedVariable* dest = nullptr;
        for (size_t i = stackNamedVariable.size(); i-- > 0 && dest == nullptr;)
            for (const auto& [n, nv] : stackNamedVariable[i].namedVariable)
                if (nv.Storage == destSlot) { dest = &nv; frameIndex = i; break; }
        if (dest == nullptr || !dest->OwnFlagActive || dest->OwnFlag == nullptr
            || dest->OwnFlag->getFunction() != fn || dest->DeclarationBlock == nullptr
            || dest->DeclarationBlock->getParent() != fn
            || dest->DeclarationBlock == builder->GetInsertBlock()) return;
        // The declaration's own store runs on every entry to q's frame, before any store here.
        llvm::StoreInst* declStore = nullptr;
        for (auto& inst : *dest->DeclarationBlock)
            if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst); st != nullptr && st->getPointerOperand() == destSlot)
            {
                declStore = st;
                break;
            }
        if (declStore == nullptr) return;
        llvm::AllocaInst* destFlag = dest->OwnFlag;   // `dest` dangles once the owner is inserted
        auto* ptrTy = llvm::cast<llvm::PointerType>(fallback.Slot->getAllocatedType());
        auto* nullPtr = llvm::ConstantPointerNull::get(ptrTy);
        auto* ownerSlot = AllocaAtEntry(ptrTy, nullptr, "coalesce.assign.owner");
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(declStore);
            builder->CreateStore(nullPtr, ownerSlot);
        }
        const std::string name = "$coalesce.assign" + std::to_string(nextDeclSequence++);
        NamedVariable owner;
        owner.Storage = ownerSlot;
        owner.BaseType = ptrTy;
        owner.TypeAndValue = destType;
        owner.TypeAndValue.VariableName = name;
        owner.IsOwning = true;
        owner.IsNewAllocated = true;
        owner.AllocAlignment = fallback.AllocAlign;
        if (fallback.CountSlot != nullptr)
            owner.RawArrayLengthStorage = AllocaAtEntry(builder->getInt64Ty(), nullptr, "coalesce.assign.count");
        owner.DeclarationBlock = dest->DeclarationBlock;
        owner.DeclarationScopeDepth = frameIndex + 1;
        owner.DeclSequence = nextDeclSequence++;
        // Stored false at entry (no release) until ResolveOwnedReleaseGates proves no copy escapes.
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, name + ".owns");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        owner.OwnFlag = gateSlot;
        owner.OwnFlagActive = true;
        // A previous fallback this store replaces is no longer reachable through q: free it now.
        auto* current = builder->CreateLoad(ptrTy, fallback.Slot, "coalesce.assign.cur");
        EmitOwningPtrCleanup(owner, current, nullptr);
        builder->CreateStore(current, ownerSlot);
        if (fallback.CountSlot != nullptr)
            builder->CreateStore(builder->CreateLoad(builder->getInt64Ty(), fallback.CountSlot),
                                 owner.RawArrayLengthStorage);
        owner.BindOrder = owner.DeclSequence;
        stackNamedVariable[frameIndex].namedVariable[name] = std::move(owner);
        fallbackOwnerGates_.push_back({ destSlot, init, ownerSlot, true });
        // q holds the join, which it never owns: its own flag-gated releases must skip it.
        builder->CreateStore(builder->getInt1(false), destFlag);
    }

void LLVMBackend::NoteFallbackRootConsumed(const llvm::Value* storage)
{
        // An explicit `delete` of the declared pointer frees the block itself: the owner stays off.
        fallbackDeletedRoots_.insert(storage);
        std::erase_if(fallbackOwnerGates_, [&](const FallbackOwnerGate& gate) { return gate.Root == storage; });
    }

/*
 * A by-value capture of a tracked pointer: `store` writes it into a fresh closure environment. True when
 * the closure may outlive the frame's own locals or its body may keep the pointer; otherwise `reads` gets
 * every read of a local that holds the closure.
 */
bool LLVMBackend::CapturedPointerMayEscape(const llvm::StoreInst* store,
                                           llvm::SmallVectorImpl<const llvm::Instruction*>& reads)
{
        const llvm::Value* env = store->getPointerOperand();
        while (const auto* step = llvm::dyn_cast<llvm::Instruction>(env))
        {
            const bool untag = step->getOpcode() == llvm::Instruction::And
                && llvm::isa<llvm::ConstantInt>(step->getOperand(1));
            if (!untag && !llvm::isa<llvm::GetElementPtrInst>(step) && !llvm::isa<llvm::PtrToIntInst>(step)
                && !llvm::isa<llvm::IntToPtrInst>(step)) break;
            env = step->getOperand(0);
        }
        const auto* made = llvm::dyn_cast<llvm::CallInst>(env);
        if (made == nullptr || made->getCalledFunction() == nullptr
            || !made->getCalledFunction()->getName().starts_with("___closure_env_new")) return true;
        const llvm::InsertValueInst* closure = nullptr;
        for (const llvm::User* use : made->users())
            if (const auto* pair = llvm::dyn_cast<llvm::InsertValueInst>(use))
            {
                if (closure != nullptr || pair->getType() != GetClosureFatPtrType()) return true;
                closure = pair;
            }
            // Any other use only fills the environment in.
            else if (!llvm::isa<llvm::PtrToIntInst>(use)) return true;
        const auto* code = closure == nullptr ? nullptr : llvm::dyn_cast<llvm::Constant>(closure->getAggregateOperand());
        const auto* body = code == nullptr ? nullptr
            : llvm::dyn_cast_or_null<llvm::Function>(code->getAggregateElement(0u));
        if (body == nullptr || body->arg_size() == 0
            || ParameterRetainsArgument(body, static_cast<unsigned>(body->arg_size()) - 1)) return true;
        llvm::SmallPtrSet<const llvm::Value*, 16> seen{ closure };
        llvm::SmallVector<const llvm::Value*, 16> work{ closure };
        while (!work.empty())
        {
            const llvm::Value* v = work.pop_back_val();
            const bool isSlot = llvm::isa<llvm::AllocaInst>(v);
            for (const llvm::User* use : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(use);
                if (inst == nullptr) return true;
                if (const auto* kept = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (isSlot && kept->getValueOperand() != v) continue;
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(kept->getPointerOperand());
                    if (isSlot || slot == nullptr || slot->getAllocatedType() != GetClosureFatPtrType()) return true;
                    if (seen.insert(slot).second) work.push_back(slot);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    // Calling the closure: the body was judged above. Its destructor drops the environment.
                    if (callee == nullptr && !isSlot && v->getType() != GetClosureFatPtrType()) continue;
                    if (callee == nullptr) return true;
                    if (callee->hasFnAttribute(kClosureDtorAttr)) continue;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                        if (call->getArgOperand(i) == v && (isSlot || ClosureParameterMayEscape(callee, i))) return true;
                    continue;
                }
                const bool isRead = llvm::isa<llvm::LoadInst>(inst) && isSlot;
                if (isRead) reads.push_back(inst);
                if (!isRead && !llvm::isa<llvm::ExtractValueInst>(inst) && !llvm::isa<llvm::PtrToIntInst>(inst)
                    && !llvm::isa<llvm::IntToPtrInst>(inst) && !llvm::isa<llvm::ICmpInst>(inst)
                    && inst->getOpcode() != llvm::Instruction::And) return true;
                if (!llvm::isa<llvm::ICmpInst>(inst) && seen.insert(inst).second) work.push_back(inst);
            }
        }
        return false;
    }

// Whether `goal` can run after `from` with no definition in between (a store into `slot`, or `goal` itself).
static bool ReachedAfter(const llvm::Instruction* from, const llvm::Instruction* goal, const llvm::Value* slot)
{
        // 1: reached, 0: redefined on the way, -1: ran through the block.
        auto scan = [&](llvm::BasicBlock::const_iterator at, const llvm::BasicBlock* block) {
            for (; at != block->end(); ++at)
            {
                if (&*at == goal) return 1;
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&*at);
                    slot != nullptr && store != nullptr && store->getPointerOperand() == slot) return 0;
            }
            return -1;
        };
        std::vector<const llvm::BasicBlock*> work;
        std::unordered_set<const llvm::BasicBlock*> seen;
        auto leave = [&](const llvm::BasicBlock* block) {
            for (const auto* next : llvm::successors(block))
                if (seen.insert(next).second) work.push_back(next);
        };
        if (const int first = scan(std::next(from->getIterator()), from->getParent()); first >= 0) return first == 1;
        leave(from->getParent());
        while (!work.empty())
        {
            const auto* block = work.back();
            work.pop_back();
            const int found = scan(block->begin(), block);
            if (found == 1) return true;
            if (found < 0) leave(block);
        }
        return false;
    }

// Whether one of `releases` can run between `value` being computed and `use` reading it (SSA: `value`
// dominates `use`, so the walk back from the use ends there).
static bool ReleasedBeforeUse(const llvm::Value* value, const llvm::Instruction* use,
                              const llvm::SmallPtrSetImpl<const llvm::Instruction*>& releases)
{
        const auto* def = llvm::dyn_cast<llvm::Instruction>(value);
        if (def == nullptr || releases.empty()) return false;
        // 1: a release first, 0: the definition first, -1: neither in this block.
        auto scan = [&](llvm::BasicBlock::const_iterator at, const llvm::BasicBlock* block) {
            while (at != block->begin())
            {
                --at;
                if (&*at == def) return 0;
                if (releases.contains(&*at)) return 1;
            }
            return -1;
        };
        llvm::SmallVector<const llvm::BasicBlock*, 8> work;
        llvm::SmallPtrSet<const llvm::BasicBlock*, 16> seen;
        auto enter = [&](const llvm::BasicBlock* block) { if (seen.insert(block).second) work.push_back(block); };
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(use))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                if (phi->getIncomingValue(i) == value) enter(phi->getIncomingBlock(i));
        }
        else
        {
            const int found = scan(use->getIterator(), use->getParent());
            if (found >= 0) return found == 1;
            for (const auto* before : llvm::predecessors(use->getParent())) enter(before);
        }
        while (!work.empty())
        {
            const auto* block = work.pop_back_val();
            const int found = scan(block->end(), block);
            if (found == 1) return true;
            if (found < 0) for (const auto* before : llvm::predecessors(block)) enter(before);
        }
        return false;
    }

bool LLVMBackend::FallbackSlotMayEscape(const llvm::AllocaInst* root, const llvm::AllocaInst* owner,
                                        const std::unordered_set<const llvm::Value*>& leavingLoads,
                                        const std::unordered_set<const llvm::Value*>& flagGatedCleanups)
{
        // Escape = a copy of the block that may be read after the owner released it, or that is stored
        // or retained out of the frame's plain locals: a return, a field, global or element store, an
        // unmodelled user, a keeping callee. A copy into another plain local is followed.
        // The owner's releases, each only once the owner can hold a block.
        llvm::SmallVector<const llvm::Instruction*, 4> releases;
        llvm::SmallPtrSet<const llvm::Instruction*, 4> releaseSet;
        for (const llvm::User* u : owner->users())
            if (const auto* release = llvm::dyn_cast<llvm::LoadInst>(u))
                if (std::ranges::any_of(owner->users(), [&](const llvm::User* w) {
                        const auto* fill = llvm::dyn_cast<llvm::StoreInst>(w);
                        return fill != nullptr && !llvm::isa<llvm::ConstantPointerNull>(fill->getValueOperand())
                            && ReachedAfter(fill, release, nullptr); }))
                {
                    releases.push_back(release);
                    releaseSet.insert(release);
                }
        auto readAfterRelease = [&](const llvm::Instruction* read, const llvm::Value* slot) {
            return std::ranges::any_of(releases, [&](const auto* release) {
                return ReachedAfter(release, read, slot); });
        };
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        auto enqueue = [&](const llvm::Value* v) { if (visited.insert(v).second) work.push_back(v); };
        // A local holding the block: only whole loads and stores of it are modelled.
        auto enqueueSlot = [&](const llvm::AllocaInst* slot) {
            for (const llvm::User* u : slot->users())
            {
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(u);
                    st != nullptr && st->getPointerOperand() == slot && st->getValueOperand() != slot) continue;
                const auto* ld = llvm::dyn_cast<llvm::LoadInst>(u);
                if (ld == nullptr || ld->getPointerOperand() != slot) return false;
                // The slot's own releases run behind its flag, which is off while it holds this block.
                if (flagGatedCleanups.contains(ld) || ld->hasMetadata("cflat.own-release-read")) continue;
                if (leavingLoads.contains(ld)) return false;   // `move r` hands the block on
                if (slot != root && readAfterRelease(ld, slot)) return false;
                enqueue(ld);
            }
            return true;
        };
        // `q = q ?? mk()` in a loop puts the old block back into q, and the release of that turn frees it.
        std::optional<bool> rootReread;
        auto rootReadAfterRelease = [&] {
            if (!rootReread)
                rootReread = std::ranges::any_of(root->users(), [&](const llvm::User* u) {
                    const auto* ld = llvm::dyn_cast<llvm::LoadInst>(u);
                    return ld != nullptr && !flagGatedCleanups.contains(ld)
                        && !ld->hasMetadata("cflat.own-release-read") && readAfterRelease(ld, root); });
            return *rootReread;
        };
        visited.insert(root);
        if (!enqueueSlot(root)) return true;
        while (!work.empty())
        {
            if (visited.size() > kMaxRetainUses) return true;
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) return true;
                if (llvm::isa<llvm::ICmpInst>(inst)) continue;
                // A value held across the release: `for (x in q.items) { q = p ?? mk(); }`.
                if (ReleasedBeforeUse(v, inst, releaseSet)) return true;
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (st->getValueOperand() != v) continue;      // writing THROUGH the block
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(st->getPointerOperand());
                    if (slot != nullptr && slot->getAllocatedType()->isPointerTy() && !slot->isArrayAllocation())
                    {
                        // `delete r` frees the block through the copy.
                        if (slot == owner || fallbackDeletedRoots_.contains(slot)) return true;
                        if (slot == root && rootReadAfterRelease()) return true;
                        if (visited.insert(slot).second && !enqueueSlot(slot)) return true;
                        continue;
                    }
                    llvm::SmallVector<const llvm::Instruction*, 4> reads;
                    if (CapturedPointerMayEscape(st, reads)) return true;
                    for (const auto* read : reads)
                        if (readAfterRelease(read, llvm::cast<llvm::LoadInst>(read)->getPointerOperand())) return true;
                    continue;
                }
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    if (TypeHoldsPointer(ld->getType())) enqueue(ld);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr) return true;
                    if (CallIsPointerOpaqueIntrinsic(callee))
                    {
                        if (callee->getName().starts_with("llvm.mem")) return true;
                        continue;
                    }
                    bool passedAsArg = false;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                    {
                        if (call->getArgOperand(i) != v) continue;
                        passedAsArg = true;
                        if (!ParameterRetainsArgument(callee, i, 0)) continue;
                        // Kept only by being handed back: the result is followed instead.
                        if (ParameterRetainsArgumentPastCall(callee, i, 0)) return true;
                        enqueue(call);
                    }
                    if (!passedAsArg) return true;
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    enqueue(inst);
                    continue;
                }
                return true;   // a return, an aggregate insert, or any unmodelled use
            }
        }
        return false;
    }

void LLVMBackend::RegisterUniqueFieldRead(llvm::Value* value, llvm::Value* storage,
                                          const std::string& nullKey)
{
        NamedVariable variable;
        for (const auto& entry : uniqueFieldReadValues_)
            if (entry.second.Storage == storage && !entry.second.Variable.FieldName.empty())
            {
                variable = entry.second.Variable;
                break;
            }
        RegisterUniqueFieldRead(value, storage, nullKey, variable);
}

void LLVMBackend::RegisterUniqueFieldRead(llvm::Value* value, llvm::Value* storage,
                                          const std::string& nullKey,
                                          const NamedVariable& variable)
{
        if (value == nullptr || storage == nullptr) return;
        for (auto& entry : uniqueFieldReadValues_)
            if (entry.first == value)
            {
                entry.second.Storage = storage;
                entry.second.Block = builder != nullptr && builder->GetInsertBlock() != nullptr
                    ? builder->GetInsertBlock() : nullptr;
                entry.second.NullKey = nullKey;
                entry.second.Variable = variable;
                return;
            }
        uniqueFieldReadValues_.push_back({
            value,
            { storage, builder != nullptr && builder->GetInsertBlock() != nullptr
                ? builder->GetInsertBlock() : nullptr, nullKey, variable }
        });
    }

void LLVMBackend::MarkUniqueFieldReadExplicitMove(const llvm::Value* value,
                                                   const llvm::Value* storage,
                                                   const llvm::BasicBlock* block)
{
        if (value == nullptr && storage == nullptr) return;
        auto direct = std::find_if(uniqueFieldReadValues_.rbegin(), uniqueFieldReadValues_.rend(),
            [&](const auto& entry) {
                return entry.first == value
                    || (storage != nullptr && entry.second.Storage == storage
                        && (block == nullptr || entry.second.Block == block));
            });
        if (direct != uniqueFieldReadValues_.rend())
        {
            direct->second.IsExplicitMove = true;
            direct->second.Variable.IsExplicitMove = true;
        }
        for (auto& entry : uniqueFieldReadJoins_)
            if (entry.Joined == value)
                for (auto& source : entry.Sources)
                {
                    source.IsExplicitMove = true;
                    source.Variable.IsExplicitMove = true;
                }
            else if (storage != nullptr)
                for (auto& source : entry.Sources)
                    if (source.Storage == storage && (block == nullptr || source.Block == block))
                    {
                        source.IsExplicitMove = true;
                        source.Variable.IsExplicitMove = true;
                    }
}

std::string LLVMBackend::UniqueFieldReadNullKey(const llvm::Value* value) const
{
        for (const auto& entry : uniqueFieldReadValues_)
            if (entry.first == value) return entry.second.NullKey;
        return {};
    }

void LLVMBackend::PropagateUniqueFieldRead(llvm::Value* trueValue, llvm::Value* falseValue,
                                           llvm::Value* joined)
{
        if (joined == nullptr) return;

        auto direct = [&](const llvm::Value* value, llvm::BasicBlock* block,
                          std::vector<UniqueFieldReadSource>& out) -> bool {
            for (const auto& entry : uniqueFieldReadValues_)
                if (entry.first == value)
                {
                    out.push_back({ entry.second.Storage,
                        block != nullptr ? block : entry.second.Block,
                        entry.second.NullKey, entry.second.Variable,
                        entry.second.IsExplicitMove });
                    return true;
                }
            return false;
        };
        auto joinedSources = [&](const llvm::Value* value,
                                 std::vector<UniqueFieldReadSource>& out) -> bool {
            for (const auto& entry : uniqueFieldReadJoins_)
                if (entry.Joined == value)
                {
                    out.insert(out.end(), entry.Sources.begin(), entry.Sources.end());
                    return true;
                }
            return false;
        };
        auto isNull = [](const llvm::Value* value) {
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
            return constant != nullptr && constant->isNullValue();
        };
        auto collect = [&](llvm::Value* value, llvm::BasicBlock* block,
                           std::vector<UniqueFieldReadSource>& out) {
            if (isNull(value)) return true;
            if (direct(value, block, out)) return true;
            // A fresh `new` arm owns its object and has no slot to null; it adds no source.
            if (value != nullptr && IsOwnedNewTemp(value)) return true;
            return joinedSources(value, out);
        };

        std::vector<UniqueFieldReadSource> sources;
        // Like '??': an arm that is not a field read (an owning `new`, a plain pointer local) has
        // no slot to null and adds no source; each field arm is nulled on its own path only.
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(joined))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                collect(phi->getIncomingValue(i), phi->getIncomingBlock(i), sources);
        }
        else if (const auto* nullJoin = FindNullCoalesceJoin(joined))
        {
            for (const auto& arm : nullJoin->Arms)
                collect(arm.Value, arm.Block, sources);
        }
        else
        {
            collect(trueValue, nullptr, sources);
            collect(falseValue, nullptr, sources);
        }
        if (sources.empty()) return;

        for (auto& entry : uniqueFieldReadJoins_)
            if (entry.Joined == joined)
            {
                entry.Sources = std::move(sources);
                return;
            }
        uniqueFieldReadJoins_.push_back({ joined, std::move(sources) });
    }

bool LLVMBackend::IsUniqueFieldReadValue(const llvm::Value* value) const
{
        if (value == nullptr) return false;
        const llvm::Value* current = value;
        for (size_t depth = 0; current != nullptr && depth < 8; ++depth)
        {
            for (const auto& entry : uniqueFieldReadValues_)
                if (entry.first == current) return true;
            for (const auto& entry : uniqueFieldReadJoins_)
                if (entry.Joined == current) return true;
            auto source = coreUniqueGetterSource_.find(current);
            if (source == coreUniqueGetterSource_.end()) return false;
            current = source->second;
        }
        return false;
    }

const LLVMBackend::UniqueFieldReadJoin* LLVMBackend::FindUniqueFieldReadJoin(
    const llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& entry : uniqueFieldReadJoins_)
            if (entry.Joined == value) return &entry;
        return nullptr;
    }

const LLVMBackend::UniqueFieldReadSource* LLVMBackend::FindUniqueFieldReadSource(
        const llvm::Value* storage, const llvm::BasicBlock* block) const
{
        if (storage == nullptr) return nullptr;
        for (auto it = uniqueFieldReadValues_.rbegin(); it != uniqueFieldReadValues_.rend(); ++it)
            if (it->second.Storage == storage
                && (block == nullptr || it->second.Block == block))
                return &it->second;
        return nullptr;
    }

const LLVMBackend::UniqueFieldReadSource* LLVMBackend::FindUniqueFieldReadValueSource(
        const llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        const llvm::Value* current = value;
        for (size_t depth = 0; current != nullptr && depth < 8; ++depth)
        {
            for (auto it = uniqueFieldReadValues_.rbegin(); it != uniqueFieldReadValues_.rend(); ++it)
                if (it->first == current) return &it->second;
            auto source = coreUniqueGetterSource_.find(current);
            if (source == coreUniqueGetterSource_.end()) return nullptr;
            current = source->second;
        }
        return nullptr;
}

void LLVMBackend::RegisterJoinArmCastOccurrence(const llvm::Value* joined, unsigned index, size_t occurrence)
{
        if (joined == nullptr) return;
        for (auto& entry : joinArmOccurrences_)
            if (entry.Joined == joined && entry.Index == index) { entry.Occurrence = occurrence; return; }
        joinArmOccurrences_.push_back({ joined, index, occurrence });
    }

size_t LLVMBackend::JoinArmCastOccurrence(const llvm::Value* joined, unsigned index, size_t fallback) const
{
        if (joined == nullptr) return fallback;
        for (const auto& entry : joinArmOccurrences_)
            if (entry.Joined == joined && entry.Index == index) return entry.Occurrence;
        return fallback;
    }

void LLVMBackend::PromoteCastOccurrence(llvm::Value* value, size_t from)
{
        if (value == nullptr || from == currentCastOccurrence_) return;
        if (IsCodeValueDataCast(value, from)) RegisterCodeValueDataCast(value);
        if (IsDataValueCodeCast(value, from)) RegisterDataValueCodeCast(value);
    }

void LLVMBackend::RegisterOwningTempUniqueField(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* entry : owningTempUniqueFields_) if (entry == value) return;
        owningTempUniqueFields_.push_back(value);
    }

void LLVMBackend::RegisterOwningTempRawPointerField(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* entry : owningTempRawPointerFields_) if (entry == value) return;
        owningTempRawPointerFields_.push_back(value);
    }

void LLVMBackend::RegisterOwningTempRawPointerFieldAddress(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* entry : owningTempRawPointerFieldAddresses_) if (entry == value) return;
        owningTempRawPointerFieldAddresses_.push_back(value);
    }

void LLVMBackend::RegisterOwningTempRawPointerFieldOwner(llvm::Value* result, llvm::Value* storage)
{
        if (result == nullptr || storage == nullptr) return;
        for (const auto& entry : owningTempRawPointerFieldOwners_)
            if (entry.Result == result && entry.Storage == storage) return;
        owningTempRawPointerFieldOwners_.push_back({ result, storage });
    }

std::vector<llvm::Value*> LLVMBackend::FindOwningTempRawPointerFieldOwners(
        const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return {};
        std::vector<llvm::Value*> owners;
        auto append = [&](const llvm::Value* source) {
            for (auto* storage : FindOwningTempRawPointerFieldOwners(source, depth + 1))
                if (std::find(owners.begin(), owners.end(), storage) == owners.end())
                    owners.push_back(storage);
        };
        for (const auto& entry : owningTempRawPointerFieldOwners_)
            if (entry.Result == value
                && std::find(owners.begin(), owners.end(), entry.Storage) == owners.end())
                owners.push_back(entry.Storage);
        if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
            append(gep->getPointerOperand());
        else if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
            append(cast->getOperand(0));
        else if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value))
            append(extract->getAggregateOperand());
        else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                append(phi->getIncomingValue(i));
        else if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
            for (const auto& arm : join->Arms)
                append(arm.Value);
        else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
        {
            append(select->getTrueValue());
            append(select->getFalseValue());
        }
        return owners;
    }

bool LLVMBackend::IsLedgeredOwningTempUniqueField(const llvm::Value* value) const
{
        for (auto* entry : owningTempUniqueFields_) if (entry == value) return true;
        return false;
    }

bool LLVMBackend::JoinCarriesOwningTempUniqueField(const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (IsLedgeredOwningTempUniqueField(value)) return true;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (JoinCarriesOwningTempUniqueField(phi->getIncomingValue(i), depth + 1)) return true;
            return false;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
        {
            for (const auto& arm : join->Arms)
                if (JoinCarriesOwningTempUniqueField(arm.Value, depth + 1)) return true;
            return false;
        }
        return false;
    }

bool LLVMBackend::BoxedJoinCarriesOwningTempUniqueField(llvm::Value* value, int depth)
{
        if (value == nullptr || depth > kMaxJoinArmDepth || IsMovedOutPtrValue(value)) return false;
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (BoxedJoinCarriesOwningTempUniqueField(phi->getIncomingValue(i), depth + 1)) return true;
            return false;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
        {
            for (const auto& arm : join->Arms)
                if (BoxedJoinCarriesOwningTempUniqueField(arm.Value, depth + 1)) return true;
            return false;
        }
        // An interface value holds its object in slot 1.
        if (auto* box = llvm::dyn_cast<llvm::InsertValueInst>(value))
            return box->getNumIndices() == 1 && box->getIndices()[0] == 1
                && BoxedJoinCarriesOwningTempUniqueField(box->getInsertedValueOperand(), depth + 1);
        return JoinCarriesOwningTempUniqueField(value, depth + 1);
    }

bool LLVMBackend::JoinCarriesOwningTempRawPointerField(const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (std::find(owningTempRawPointerFields_.begin(), owningTempRawPointerFields_.end(), value)
            != owningTempRawPointerFields_.end()) return true;
        if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
            return JoinCarriesOwningTempRawPointerField(gep->getPointerOperand(), depth + 1);
        if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
            return JoinCarriesOwningTempRawPointerField(cast->getOperand(0), depth + 1);
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (JoinCarriesOwningTempRawPointerField(phi->getIncomingValue(i), depth + 1)) return true;
            return false;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
        {
            for (const auto& arm : join->Arms)
                if (JoinCarriesOwningTempRawPointerField(arm.Value, depth + 1)) return true;
            return false;
        }
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return JoinCarriesOwningTempRawPointerField(select->getTrueValue(), depth + 1)
                || JoinCarriesOwningTempRawPointerField(select->getFalseValue(), depth + 1);
        return false;
    }

bool LLVMBackend::JoinCarriesOwningTempRawPointerFieldAddress(
    const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (std::find(owningTempRawPointerFieldAddresses_.begin(),
                      owningTempRawPointerFieldAddresses_.end(), value)
            != owningTempRawPointerFieldAddresses_.end()) return true;
        if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
            return JoinCarriesOwningTempRawPointerFieldAddress(gep->getPointerOperand(), depth + 1);
        if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
            return JoinCarriesOwningTempRawPointerFieldAddress(cast->getOperand(0), depth + 1);
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (JoinCarriesOwningTempRawPointerFieldAddress(
                        phi->getIncomingValue(i), depth + 1)) return true;
            return false;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
        {
            for (const auto& arm : join->Arms)
                if (JoinCarriesOwningTempRawPointerFieldAddress(arm.Value, depth + 1)) return true;
            return false;
        }
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return JoinCarriesOwningTempRawPointerFieldAddress(select->getTrueValue(), depth + 1)
                || JoinCarriesOwningTempRawPointerFieldAddress(select->getFalseValue(), depth + 1);
        return false;
    }

void LLVMBackend::RegisterLaunderedTempUniqueField(llvm::Value* result, const std::string& calleeName,
                                                   const std::string& access)
{
        if (result == nullptr) return;
        for (auto& entry : launderedTempUniqueFields_)
            if (entry.Result == result) return;   // first launder wins: it names the inner field
        launderedTempUniqueFields_.push_back({ result, calleeName, access });
    }

const LLVMBackend::LaunderedTempUniqueField* LLVMBackend::FindLaunderedTempUniqueField(
        const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return nullptr;
        for (const auto& entry : launderedTempUniqueFields_)
            if (entry.Result == value) return &entry;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (const auto* hit = FindLaunderedTempUniqueField(phi->getIncomingValue(i), depth + 1))
                    return hit;
            return nullptr;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
            for (const auto& arm : join->Arms)
                if (const auto* hit = FindLaunderedTempUniqueField(arm.Value, depth + 1)) return hit;
        return nullptr;
    }

void LLVMBackend::RegisterPendingLaunderTempUniqueField(llvm::Value* result,
        const std::vector<std::pair<const llvm::Function*, unsigned>>& conds,
        const std::string& calleeName, const std::string& access)
{
        if (result == nullptr || conds.empty()) return;
        for (auto& entry : pendingLaunderTempUniqueFields_)
            if (entry.Result == result) return;   // first launder wins, as in the eager ledger
        pendingLaunderTempUniqueFields_.push_back({ result, conds, calleeName, access });
    }

const LLVMBackend::PendingLaunderTempUniqueField*
LLVMBackend::FindPendingLaunderTempUniqueField(const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return nullptr;
        for (const auto& entry : pendingLaunderTempUniqueFields_)
            if (entry.Result == value) return &entry;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (const auto* hit = FindPendingLaunderTempUniqueField(phi->getIncomingValue(i),
                                                                       depth + 1))
                    return hit;
            return nullptr;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
            for (const auto& arm : join->Arms)
                if (const auto* hit = FindPendingLaunderTempUniqueField(arm.Value, depth + 1))
                    return hit;
        return nullptr;
    }

bool LLVMBackend::RecordDeferredTempUniqueFieldEscape(const llvm::Value* value,
        const std::string& destDesc, const std::string& file, size_t line, size_t column)
{
        const PendingLaunderTempUniqueField* pending = FindPendingLaunderTempUniqueField(value);
        if (pending == nullptr) return false;
        deferredTempUniqueFieldEscapes_.push_back({ pending->Conds, pending->CalleeName,
                                                    pending->Access, destDesc, "", "",
                                                    file, line, column });
        return true;
    }

void LLVMBackend::RecordDeferredTempUniqueFieldSinkEscape(const llvm::Value* value,
        const std::string& functionName, const std::string& paramName)
{
        const PendingLaunderTempUniqueField* pending = FindPendingLaunderTempUniqueField(value);
        if (pending == nullptr) return;
        deferredTempUniqueFieldEscapes_.push_back({ pending->Conds, pending->CalleeName,
                                                    pending->Access, "", functionName, paramName,
                                                    sourceFileName, (size_t)currentLine,
                                                    (size_t)currentColumn });
    }

std::string LLVMBackend::DescribeLaunderedTempUniqueFieldEscape(const std::string& calleeName,
        const std::string& access, const std::string& destDesc)
{
        std::string field = access.empty() ? std::string("a unique field")
                                           : std::format("unique field '{}'", access);
        return std::format(
            "cannot store the result of '{}' into {} - '{}' may return its argument, which "
            "here is {} of a temporary, and the temporary's synthesized destructor frees "
            "the pointee at the end of this statement. Bind the whole call result to a "
            "local first and pass the field read from that local.",
            calleeName, destDesc, calleeName, field);
    }

std::string LLVMBackend::DescribeTempUniqueFieldSinkEscape(const std::string& functionName,
        const std::string& paramName)
{
        return std::format(
            "call to '{}': cannot pass a unique field of a temporary to parameter '{}', which "
            "takes ownership - the temporary's synthesized destructor frees the pointee at the "
            "end of this statement, so the callee would own freed memory. Bind the whole call "
            "result to a local first and 'move' the field out of that local.",
            functionName, paramName);
    }

bool LLVMBackend::LaunderCondsAllProve(
        const std::vector<std::pair<const llvm::Function*, unsigned>>& conds)
{
        for (const auto& cond : conds)
        {
            if (cond.first == nullptr || !FunctionBodyIsComplete(cond.first)) return false;
            if (!ParameterMayReachReturn(cond.first, cond.second)) return false;
        }
        return !conds.empty();
    }

/*
 * The RETURN half of the record-then-resolve pair. Runs after the STORE half, which is the order
 * the eager path has within a statement: the argument gate fires at the call, the destination
 * gate at the store that follows it.
 */
void LLVMBackend::ResolveDeferredTempUniqueFieldEscapes()
{
        std::vector<DeferredTempUniqueFieldEscape> pending;
        pending.swap(deferredTempUniqueFieldEscapes_);
        // ONE diagnostic per compile: LogError throws out of this loop, exactly as in the
        // store half's resolve.
        for (const auto& entry : pending)
        {
            if (!LaunderCondsAllProve(entry.Conds)) continue;
            ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
            // LogError throws, so exactly one of these ever runs.
            if (!entry.SinkFunction.empty())
                LogError(DescribeTempUniqueFieldSinkEscape(entry.SinkFunction, entry.SinkParam));
            else
                LogError(DescribeLaunderedTempUniqueFieldEscape(entry.CalleeName, entry.Access,
                                                                entry.DestDesc));
        }
    }

std::vector<llvm::Value*> LLVMBackend::FindPendingStructTempOwnersOf(const llvm::Value* value) const
{
        std::vector<llvm::Value*> owners;
        auto pendingTemp = [&](const llvm::Value* v) -> llvm::Value* {
            for (const auto& temp : pendingOwnedStructTemps)
                if (temp.Alloca == v) return temp.Alloca;
            return nullptr;
        };
        auto add = [&](llvm::Value* owner) {
            if (owner != nullptr && std::find(owners.begin(), owners.end(), owner) == owners.end())
                owners.push_back(owner);
        };
        std::vector<const llvm::Value*> pending{ value };
        std::unordered_set<const llvm::Value*> seen;
        while (!pending.empty() && seen.size() < 64)
        {
            const llvm::Value* v = pending.back();
            pending.pop_back();
            if (v == nullptr || !seen.insert(v).second) continue;
            if (llvm::Value* owner = pendingTemp(v))
            {
                add(owner);
                continue;
            }
            for (llvm::Value* owner : FindOwningTempRawPointerFieldOwners(v)) add(owner);
            // A value spilled into a pending temp names it (`store %call, %owntemp`).
            // Constants carry no use list (LLVM asserts on users() of one).
            if (v->hasUseList())
                for (const llvm::User* user : v->users())
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getValueOperand() == v)
                        add(pendingTemp(store->getPointerOperand()));
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(v))
                pending.push_back(load->getPointerOperand());
            else if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(v))
                pending.push_back(gep->getPointerOperand());
            else if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(v))
                pending.push_back(cast->getOperand(0));
            else if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(v))
                pending.push_back(extract->getAggregateOperand());
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(v))
                for (const llvm::Value* incoming : phi->incoming_values()) pending.push_back(incoming);
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(v))
            {
                pending.push_back(select->getTrueValue());
                pending.push_back(select->getFalseValue());
            }
            else if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(v))
                for (const llvm::User* user : slot->users())
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == slot)
                        pending.push_back(store->getValueOperand());
        }
        return owners;
    }

llvm::StoreInst* LLVMBackend::GateOwnedStructTemps(const std::vector<llvm::Value*>& owners,
                                                   const llvm::Value* value)
{
        if (!IsInsertBlockLive()) return nullptr;
        std::vector<llvm::Value*> targets;
        for (const auto& temp : pendingOwnedStructTemps)
            if (temp.Alloca != nullptr
                && std::find(owners.begin(), owners.end(), temp.Alloca) != owners.end())
                targets.push_back(temp.Alloca);
        if (targets.empty()) targets = FindPendingStructTempOwnersOf(value);
        llvm::AllocaInst* gateSlot = nullptr;
        llvm::StoreInst* gate = nullptr;
        auto entryStore = [&](llvm::AllocaInst* slot, bool flag) {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(slot->getParent(), std::next(slot->getIterator()));
            return builder->CreateStore(builder->getInt1(flag), slot);
        };
        for (auto& temp : pendingOwnedStructTemps)
        {
            if (temp.Alloca == nullptr
                || std::find(targets.begin(), targets.end(), temp.Alloca) == targets.end())
                continue;
            if (gateSlot == nullptr)
            {
                gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "rawptr.store.gate");
                gate = entryStore(gateSlot, false);
            }
            llvm::Value* open = builder->CreateLoad(builder->getInt1Ty(), gateSlot, "rawptr.gate");
            if (temp.LiveFlag == nullptr)
            {
                auto* flag = AllocaAtEntry(builder->getInt1Ty(), nullptr, "owntemp.livef");
                entryStore(flag, true);
                temp.LiveFlag = flag;
            }
            else
                open = builder->CreateAnd(
                    builder->CreateLoad(builder->getInt1Ty(), temp.LiveFlag, "owntemp.live"), open);
            builder->CreateStore(open, temp.LiveFlag);
        }
        return gate;
    }

void LLVMBackend::RecordDeferredRawPointerCalleeStore(const llvm::Function* callee,
        size_t argIndex, const std::string& paramName, size_t line, size_t column,
        const std::vector<llvm::Value*>& owners, const llvm::Value* argValue, bool refuse)
{
        DeferredRawPointerCalleeStore entry{ callee, argIndex, paramName, sourceFileName,
                                             line, column, activeExpectScope_ };
        entry.Refuse = refuse;
        // The owner's destruction waits on a gate opened only by a None verdict: an Unknown one
        // keeps the owner alive (a leak), never a use after free.
        entry.Gate = GateOwnedStructTemps(owners, argValue);
        deferredRawPointerCalleeStores_.push_back(std::move(entry));
    }

void LLVMBackend::RecordDeferredReturnBorrow(std::vector<DeferredCallBorrow> borrows, std::string frameMessage,
                                             std::string aliasMessage, size_t line, size_t column,
                                             std::string unprovenMessage)
{
        DeferredRawPointerCalleeStore entry;
        entry.File = sourceFileName;
        entry.Line = line;
        entry.Column = column;
        entry.Owner = activeExpectScope_;
        entry.Borrows = std::move(borrows);
        entry.FrameMessage = std::move(frameMessage);
        entry.AliasMessage = std::move(aliasMessage);
        entry.InterfaceName = currentFunctionReturnTypeName;
        entry.UnprovenMessage = std::move(unprovenMessage);
        deferredRawPointerCalleeStores_.push_back(std::move(entry));
    }

std::string LLVMBackend::ArgumentReachTypeKey(const llvm::Value* argument) const
{
        llvm::Type* passed = argument->getType();
        // A struct passed in its C ABI form: a non-pointer load of a struct copy slot.
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(argument); load != nullptr && !passed->isPointerTy())
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()->stripPointerCasts());
                slot != nullptr && slot->getAllocatedType()->isStructTy()
                && load->getModule()->getDataLayout().getTypeAllocSize(passed)
                    == load->getModule()->getDataLayout().getTypeAllocSize(slot->getAllocatedType()))
                passed = slot->getAllocatedType();
        const auto* type = llvm::dyn_cast<llvm::StructType>(passed);
        if (type == nullptr || !type->hasName() || type == GetFatPtrType()) return std::string();
        return type->getName().str();
    }

bool LLVMBackend::TypeMayReachImplementer(const std::string& typeName, const std::string& iface) const
{
        static const std::set<std::string> scalars = {
            "bool", "char", "uchar", "schar", "byte", "sbyte", "short", "ushort", "int", "uint", "long",
            "ulong", "longlong", "ulonglong", "float", "double", "longdouble", "half", "int8", "int16",
            "int32", "int64", "uint8", "uint16", "uint32", "uint64", "size_t", "wchar", "char16", "char32",
            "i1", "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "f16", "f32", "f64" };
        auto derivesFrom = [&](const std::string& name) {
            std::vector<std::string> work{ name };
            std::set<std::string> seen;
            while (!work.empty())
            {
                std::string next = std::move(work.back());
                work.pop_back();
                if (next == iface) return true;
                if (!seen.insert(next).second) continue;
                if (auto parents = interfaceParents.find(next); parents != interfaceParents.end())
                    work.insert(work.end(), parents->second.begin(), parents->second.end());
            }
            return false;
        };
        std::set<std::string> visited;
        std::function<bool(const std::string&)> reach = [&](const std::string& name) {
            if (name.empty() || IsInterfaceType(name)) return true;
            if (name.rfind("__", 0) == 0) return true;  // compiler-internal: closure / function fat pointers
            if (cxxRecordEntries_.count(name) != 0 || pendingCxxRecordProjections_.count(name) != 0)
                return true;  // a foreign C / C++ record
            auto found = dataStructures.find(name);
            if (found == dataStructures.end()) return scalars.count(name) == 0;  // generic, opaque, void
            if (!visited.insert(name).second) return false;
            const StructData& data = found->second;
            if (data.StructType == nullptr || data.StructType->isOpaque() || data.IsUnion || data.CxxOffsetLayout)
                return true;
            if (data.VTables.count(iface) != 0) return true;
            for (const std::string& implemented : data.Interfaces)
                if (derivesFrom(implemented)) return true;
            for (const auto& field : data.StructFields)
                if (field.IsInterface || field.IsFunctionPointer || reach(field.TypeName)
                    || ((field.Pointer || field.PointerDepth > 0) && (field.TypeName == "i8" || field.TypeName == "void")))
                    return true;  // an untyped pointer may address anything
            return false;
        };
        return reach(typeName);
    }

std::string LLVMBackend::DeferredCalleeStoreMessage(const DeferredRawPointerCalleeStore& entry)
{
        return entry.ResolvedMessage.empty() ? DescribeRawPointerCalleeStore(entry.ParamName) : entry.ResolvedMessage;
    }

void LLVMBackend::ResolveRawPointerCalleeStoreVerdicts()
{
        for (auto& entry : deferredRawPointerCalleeStores_)
        {
            if (entry.Resolved || entry.Borrows.empty()) continue;
            // T522: every body is emitted now; the worst root among the arguments each callee's
            // summary selects (all of them when unknown) decides. 2 = OwnedLocal..Alias, 3 = frame.
            NoCurrentFunctionScope noCurrent(this);
            // Compositional: an argument's nested deferred calls count only when the summary
            // selects that argument (a pointer read through a nested result keeps it, conservatively).
            std::function<int(const DeferredCallBorrow&)> contribution = [&](const DeferredCallBorrow& borrow) {
                int result = 0;
                std::vector<std::pair<unsigned, unsigned>> indexes;
                const auto* callee = llvm::dyn_cast_or_null<llvm::Function>(static_cast<llvm::Value*>(borrow.Callee));
                const bool known = callee != nullptr && ReturnBorrowedArguments(callee, indexes);
                if (!known)
                    for (unsigned i = 0; i < borrow.ArgRoots.size(); ++i)
                    {
                        // Type narrowing: an argument reaching no implementer of the returned interface
                        // (now that every implementer is registered) cannot hold the returned object.
                        if (borrow.NarrowByInterface && i < borrow.ArgTypes.size() && IsInterfaceType(entry.InterfaceName)
                            && !TypeMayReachImplementer(borrow.ArgTypes[i], entry.InterfaceName))
                            continue;
                        indexes.push_back({ i, 0u });
                    }
                for (auto [index, derefs] : indexes)
                {
                    if (index >= borrow.ArgRoots.size()) continue;
                    result = std::max(result, borrow.ArgRoots[index][std::min<unsigned>(derefs, 4u)]);
                    if (index < borrow.ArgChildren.size())
                        for (const auto& child : borrow.ArgChildren[index])
                            result = std::max(result, contribution(child));
                }
                return result;
            };
            int worst = 0;
            for (const auto& borrow : entry.Borrows) worst = std::max(worst, contribution(borrow));
            entry.Resolved = true;
            entry.Verdict = worst == 0 ? RawPointerStoreVerdict::None : RawPointerStoreVerdict::Stores;
            entry.ResolvedMessage = worst == 2 ? entry.AliasMessage
                : worst == 4 && !entry.UnprovenMessage.empty() ? entry.UnprovenMessage : entry.FrameMessage;
        }
        for (auto& entry : deferredRawPointerCalleeStores_)
        {
            if (entry.Resolved) continue;
            entry.Verdict = ClassifyArgumentStoreOutsideCall(entry.Callee, entry.ArgIndex);
            entry.Resolved = true;
            if (entry.Verdict == RawPointerStoreVerdict::Unknown
                || (entry.Verdict == RawPointerStoreVerdict::Stores && !entry.Refuse))
                continue;
            if (auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(entry.Gate))
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
        std::vector<TempUniqueFieldGate> gates;
        gates.swap(tempUniqueFieldGates_);
        for (const auto& gate : gates)
        {
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Gate);
            // A Stores verdict this ledger did not refuse (a join with a local arm) keeps its
            // frozen accept-and-destroy behaviour; only Unknown keeps the owner alive.
            if (init == nullptr
                || ClassifyArgumentStoreOutsideCall(gate.Callee, gate.ArgIndex)
                    == RawPointerStoreVerdict::Unknown)
                continue;
            init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
    }

std::string LLVMBackend::DescribeRawPointerCalleeStore(const std::string& paramName)
{
        return std::format(
            "cannot pass raw pointer from an owning temporary to parameter '{}': the callee "
            "stores it in a location that outlives the call, so the owner would be destroyed "
            "at the end of the statement; bind the whole owner to a local first",
            paramName);
    }

void LLVMBackend::RegisterDataValue(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* entry : dataValues_) if (entry == value) return;
        dataValues_.push_back(value);
    }

bool LLVMBackend::IsLedgeredDataValue(const llvm::Value* value) const
{
        for (auto* entry : dataValues_) if (entry == value) return true;
        return false;
    }

void LLVMBackend::RegisterCodeValue(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* entry : codeValues_) if (entry == value) return;
        codeValues_.push_back(value);
    }

void LLVMBackend::RegisterCodeValueDataCast(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto& entry : codeValueDataCasts_)
            if (entry.first == value && entry.second == currentCastOccurrence_) return;
        codeValueDataCasts_.push_back({ value, currentCastOccurrence_ });
    }

bool LLVMBackend::IsLedgeredCodeValue(const llvm::Value* value) const
{
        for (auto* entry : codeValues_) if (entry == value) return true;
        return false;
    }

bool LLVMBackend::IsCodeValueDataCast(const llvm::Value* value, size_t occurrence) const
{
        for (auto& entry : codeValueDataCasts_)
            if (entry.first == value && entry.second == occurrence) return true;
        return false;
    }

void LLVMBackend::RegisterDataValueCodeCast(llvm::Value* value)
{
        if (value == nullptr) return;
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return;
        if (llvm::isa<llvm::Function>(value)) return;
        for (auto& entry : dataValueCodeCasts_)
            if (entry.first == value && entry.second == currentCastOccurrence_) return;
        dataValueCodeCasts_.push_back({ value, currentCastOccurrence_ });
    }

bool LLVMBackend::IsDataValueCodeCast(const llvm::Value* value, size_t occurrence) const
{
        for (auto& entry : dataValueCodeCasts_)
            if (entry.first == value && entry.second == occurrence) return true;
        return false;
    }

bool LLVMBackend::JoinArmCarriesCodeValue(const llvm::Value* value, size_t occurrence, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (IsCodeValueDataCast(value, occurrence)) return false;
        if (llvm::isa<llvm::Function>(value)) return true;
        if (IsLedgeredCodeValue(value)) return true;
        return JoinCarriesCodeValue(value, occurrence, depth);
    }

bool LLVMBackend::JoinCarriesCodeValue(const llvm::Value* value, size_t occurrence, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (IsCodeValueDataCast(value, occurrence)) return false;
        // Each arm answers under the occurrence IT evaluated under, so a cast written on one arm
        // launders only that arm (see joinArmOccurrences_).
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                if (JoinArmCarriesCodeValue(phi->getIncomingValue(i),
                        JoinArmCastOccurrence(phi, i, occurrence), depth + 1)) return true;
            return false;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
            for (unsigned i = 0; i < join->Arms.size(); i++)
                if (JoinArmCarriesCodeValue(join->Arms[i].Value,
                        JoinArmCastOccurrence(value, i, occurrence), depth + 1)) return true;
        return false;
    }

int LLVMBackend::JoinArmDataKind(const llvm::Value* value, size_t occurrence, int depth) const
{
        if (value == nullptr) return -1;
        // The user cast THIS arm to a code type: their assertion covers this arm and no other, so
        // it is neutral here rather than blocking a sibling arm's own proof.
        if (IsDataValueCodeCast(value, occurrence)) return 0;
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return 0;
        if (llvm::isa<llvm::Function>(value)) return -1;
        // A string literal arm is a char* by construction (T185: `k ? "a" : "b"` into a code slot).
        if (const auto* literal = llvm::dyn_cast<llvm::Constant>(value);
            literal != nullptr && IsStringLiteralConstant(const_cast<llvm::Constant*>(literal))) return 1;
        if (IsLedgeredDataValue(value)) return 1;
        return JoinDeliversDataValue(value, occurrence, depth) ? 1 : -1;
    }

bool LLVMBackend::JoinDeliversDataValue(const llvm::Value* value, size_t occurrence, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        bool proven = false;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            if (phi->getNumIncomingValues() == 0) return false;
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
            {
                const int kind = JoinArmDataKind(phi->getIncomingValue(i),
                    JoinArmCastOccurrence(phi, i, occurrence), depth + 1);
                if (kind < 0) return false;
                if (kind > 0) proven = true;
            }
            return proven;
        }
        // A '?:' whose arms are both constants (string literals) folds to a select, not a PHI (T185).
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
        {
            const llvm::Value* arms[] = { select->getTrueValue(), select->getFalseValue() };
            for (unsigned i = 0; i < 2; i++)
            {
                const int kind = JoinArmDataKind(arms[i], JoinArmCastOccurrence(select, i, occurrence),
                    depth + 1);
                if (kind < 0) return false;
                if (kind > 0) proven = true;
            }
            return proven;
        }
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
        {
            if (join->Arms.empty()) return false;
            for (unsigned i = 0; i < join->Arms.size(); i++)
            {
                const int kind = JoinArmDataKind(join->Arms[i].Value,
                    JoinArmCastOccurrence(value, i, occurrence), depth + 1);
                if (kind < 0) return false;
                if (kind > 0) proven = true;
            }
            return proven;
        }
        return false;
    }

bool LLVMBackend::IsNullFunctionSlotJoin(const llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > kMaxJoinArmDepth) return false;
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()))
            {
                const std::string name = global->getName().str();
                return cxxZeroIntegerMacroNames_.count(name) != 0
                    && cxxLiteralZeroIntegerMacroNames_.count(name) == 0;
            }

        auto allNull = [&](auto&& arms, size_t count) {
            if (count == 0) return false;
            for (size_t i = 0; i < count; ++i)
                if (!IsNullFunctionSlotJoin(arms(i), depth + 1)) return false;
            return true;
        };
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            return allNull([&](size_t i) { return phi->getIncomingValue(static_cast<unsigned>(i)); },
                phi->getNumIncomingValues());
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return IsNullFunctionSlotJoin(select->getTrueValue(), depth + 1)
                && IsNullFunctionSlotJoin(select->getFalseValue(), depth + 1);
        if (const NullCoalesceJoin* join = FindNullCoalesceJoin(value))
            return allNull([&](size_t i) { return join->Arms[i].Value; }, join->Arms.size());
        return false;
    }

void LLVMBackend::RecordPendingReturnDangleCheck(llvm::AllocaInst* slot,
                                        llvm::LoadInst* returnedLoad, int line, int col,
                                        const std::string& ifaceName)
{
        if (!slot || !returnedLoad || !builder) return;
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        if (!bb || !bb->getParent()) return;
        PendingReturnDangleCheck check{ bb->getParent(), slot, returnedLoad, line, col, ifaceName };
        // Only a loop's scope frame carries a continueBlock; a lambda sees the outer function's too.
        for (const auto& frame : stackNamedVariable)
            check.InLoop = check.InLoop
                || (frame.continueBlock != nullptr && frame.continueBlock->getParent() == bb->getParent());
        pendingReturnDangleChecks_[bb->getParent()].push_back(std::move(check));
}

void LLVMBackend::RecordPendingReachingSlotCheck(PendingReturnDangleCheck check)
{
        if ((check.Slot == nullptr && !check.OwnerStillHolds) || check.Block == nullptr || check.Block->getParent() == nullptr) return;
        llvm::Function* fn = check.Block->getParent();
        check.Fn = fn;
        check.ReturnedLoad = nullptr;
        pendingReturnDangleChecks_[fn].push_back(std::move(check));
}

void LLVMBackend::DiscardPendingReturnDangleChecks(llvm::Function* F)
{
        if (!F) return;
        pendingReturnDangleChecks_.erase(F);
        endedOwners_.erase(F);
    }

bool LLVMBackend::IsOwnerVariable(const NamedVariable& nv)
{
        return !nv.IsMoved && !nv.IsAliasBorrow && !nv.TypeAndValue.IsAlias
            && (nv.IsOwning || (!nv.IsBorrowedOwningValue && !nv.IsBorrowed
                && IsOwningValueType(nv.TypeAndValue.TypeName)));
    }

void LLVMBackend::RecordEndedOwners(const StackState& frame)
{
        llvm::Function* fn = currentFunction;
        if (fn == nullptr) return;
        for (const auto& [name, nv] : frame.namedVariable)
        {
            auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(nv.Storage);
            if (slot == nullptr || slot->getFunction() != fn || !slot->getAllocatedType()->isStructTy())
                continue;
            endedOwners_[fn].push_back({ slot, nv.BindOrder != 0 ? nv.BindOrder : ~uint64_t{ 0 },
                IsOwnerVariable(nv) });
        }
    }

std::vector<llvm::AllocaInst*> LLVMBackend::EndedOwnerSlots(llvm::Function* F) const
{
        std::vector<llvm::AllocaInst*> owners;
        auto found = endedOwners_.find(F);
        if (found == endedOwners_.end()) return owners;
        // Oldest binding first: an alias local shares its owner's slot.
        std::map<llvm::AllocaInst*, const EndedOwner*> oldest;
        for (const EndedOwner& rec : found->second)
        {
            auto [pos, fresh] = oldest.try_emplace(rec.Slot, &rec);
            if (!fresh && rec.BindOrder < pos->second->BindOrder) pos->second = &rec;
        }
        for (const auto& [slot, rec] : oldest)
            if (rec->Owner) owners.push_back(slot);
        return owners;
    }

llvm::Value* LLVMBackend::NullIfaceHandleValue(const llvm::WeakVH& h)
{
        return static_cast<llvm::Value*>(h);
    }

llvm::AllocaInst* LLVMBackend::ResolveIfaceStorageLoc(llvm::Value* slot,
                                                    llvm::SmallVectorImpl<uint64_t>& path)
{
        path.clear();
        llvm::SmallVector<llvm::GetElementPtrInst*, 4> chain;
        llvm::Value* cur = slot;
        while (auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(cur))
        {
            if (chain.size() >= 8) return nullptr;
            chain.push_back(gep);
            cur = gep->getPointerOperand();
        }
        auto* base = llvm::dyn_cast_or_null<llvm::AllocaInst>(cur);
        if (base == nullptr) return nullptr;

        llvm::Type* ty = base->getAllocatedType();
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            llvm::GetElementPtrInst* gep = *it;
            if (!gep->hasAllConstantIndices()) return nullptr;
            if (gep->getSourceElementType() != ty) return nullptr;
            auto idx = gep->idx_begin();
            if (idx == gep->idx_end()) return nullptr;
            if (!llvm::cast<llvm::ConstantInt>(idx->get())->isZero()) return nullptr;
            for (++idx; idx != gep->idx_end(); ++idx)
            {
                const auto* ci = llvm::cast<llvm::ConstantInt>(idx->get());
                if (ci->getBitWidth() > 64 || ci->isNegative()) return nullptr;
                if (ci->getZExtValue() > 0xFFFFFFFFull) return nullptr;
                if (path.size() >= 8) return nullptr;
                path.push_back(ci->getZExtValue());
            }
            ty = gep->getResultElementType();
        }
        return base;
    }

llvm::GlobalVariable* LLVMBackend::ResolveIfaceStorageGlobal(llvm::Value* slot,
                                                            llvm::SmallVectorImpl<uint64_t>& path)
{
        path.clear();
        llvm::SmallVector<llvm::GEPOperator*, 4> chain;
        llvm::Value* cur = slot;
        while (auto* gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(cur))
        {
            if (chain.size() >= 8) return nullptr;
            chain.push_back(gep);
            cur = gep->getPointerOperand();
        }
        auto* base = llvm::dyn_cast_or_null<llvm::GlobalVariable>(cur);
        if (base == nullptr) return nullptr;

        llvm::Type* ty = base->getValueType();
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            llvm::GEPOperator* gep = *it;
            if (!gep->hasAllConstantIndices()) return nullptr;
            if (gep->getSourceElementType() != ty) return nullptr;
            auto idx = gep->idx_begin();
            if (idx == gep->idx_end()) return nullptr;
            if (!llvm::cast<llvm::ConstantInt>(idx->get())->isZero()) return nullptr;
            for (++idx; idx != gep->idx_end(); ++idx)
            {
                const auto* ci = llvm::cast<llvm::ConstantInt>(idx->get());
                if (ci->getBitWidth() > 64 || ci->isNegative()) return nullptr;
                if (ci->getZExtValue() > 0xFFFFFFFFull) return nullptr;
                if (path.size() >= 8) return nullptr;
                path.push_back(ci->getZExtValue());
            }
            ty = gep->getResultElementType();
        }
        return base;
    }

void LLVMBackend::RecordPendingNullIfaceDispatch(const NullIfaceDispatchSite& site, llvm::Value* slot,
                                        llvm::Value* anchor, const std::string& ifaceName)
{
        if (site.VarName.empty() || site.Line <= 0) return;
        auto* anchorInst = llvm::dyn_cast_or_null<llvm::Instruction>(anchor);
        if (slot == nullptr || anchorInst == nullptr) return;
        llvm::BasicBlock* bb = anchorInst->getParent();
        if (bb == nullptr || bb->getParent() == nullptr) return;

        // A GLOBAL receiver goes to its own ledger: its null-ness is a module-level initializer
        // and the "never assigned" fact is whole-module, neither of which is knowable here.
        if (auto* gv = llvm::dyn_cast<llvm::GlobalVariable>(slot))
        {
            pendingNullIfaceGlobal_.push_back(
                { gv, anchorInst, site.VarName, site.MemberName, ifaceName, site.IsField,
                  site.Line, site.Col, {} });
            return;
        }

        llvm::SmallVector<uint64_t, 4> path;
        llvm::AllocaInst* base = ResolveIfaceStorageLoc(slot, path);
        if (base != nullptr)
        {
            if (base->getFunction() != bb->getParent()) return;
            // A sub-object receiver must be nameable as written, or the diagnostic would name
            // the container instead of the thing that is null. No name, no record.
            std::string varName = site.VarName;
            if (!path.empty())
            {
                if (site.ReceiverText.empty()) return;
                varName = site.ReceiverText;
            }
            pendingNullIfaceDispatch_[bb->getParent()].push_back(
                { base, path, anchorInst, varName, site.MemberName, ifaceName, site.IsField,
                  site.Line, site.Col });
            return;
        }

        // Not a frame-local - try a FIELD/ELEMENT of a global: the base is a GlobalVariable
        // reached through a constant-expression GEP chain rather than a literal GlobalVariable
        // slot. Same naming rule as the sub-object-of-alloca case above.
        llvm::SmallVector<uint64_t, 4> gpath;
        llvm::GlobalVariable* gbase = ResolveIfaceStorageGlobal(slot, gpath);
        if (gbase == nullptr) return;
        std::string gVarName = site.VarName;
        if (!gpath.empty())
        {
            if (site.ReceiverText.empty()) return;
            gVarName = site.ReceiverText;
        }
        pendingNullIfaceGlobal_.push_back(
            { gbase, anchorInst, gVarName, site.MemberName, ifaceName, site.IsField,
              site.Line, site.Col, gpath });
    }

void LLVMBackend::RecordPendingNullClosure(NullSlotRole role, const std::string& name, llvm::Value* load,
                                           int line, int col)
{
        auto* read = llvm::dyn_cast_or_null<llvm::LoadInst>(load);
        if (read == nullptr || name.empty() || line <= 0 || read->getParent() == nullptr) return;
        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(read->getPointerOperand());
        if (slot == nullptr || slot->getFunction() != read->getFunction()) return;
        PendingNullIfaceDispatch record;
        record.Base = slot;
        record.Anchor = read;
        record.VarName = name;
        record.Line = line;
        record.Col = col;
        record.Role = role;
        pendingNullIfaceDispatch_[read->getFunction()].push_back(std::move(record));
}

void LLVMBackend::DiscardPendingNullIfaceDispatch(llvm::Function* F)
{
        if (!F) return;
        pendingNullIfaceDispatch_.erase(F);
        // The global ledger survives to module end, so an aborted body's records must be
        // removed here or the control-dependence test would run on a partial CFG.
        std::erase_if(pendingNullIfaceGlobal_, [F](const PendingNullIfaceGlobalAccess& r)
        {
            auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(NullIfaceHandleValue(r.Anchor));
            return inst == nullptr || inst->getFunction() == F;
        });
    }

void LLVMBackend::LogErrorMessage(const std::string& englishTemplate,
                                  const std::vector<std::string>& arguments, const std::string& hint) const
{
        std::string text = diagnosticLocalization_.Localize(englishTemplate, arguments);
        // The hint goes on with "; ...": a translation may have ended its sentence.
        if (!hint.empty() && text.ends_with('.')) text.pop_back();
        EmitError(cflat_cinterop::DemangleGeneratedCflatStructNames(text + hint),
                  cflat_cinterop::DemangleGeneratedCflatStructNames(
                      DiagnosticLocalization::FormatSourceTemplate(englishTemplate, arguments) + hint));
}

bool LLVMBackend::CheckGenericNestingLimit(const GenericTemplateState::Chain& chain, size_t maxGrown) const
{
    if (GenericTemplateState::WithinLimits(*chain, maxGrown)) return true;
    const bool tooDeep = chain->grown > maxGrown;
    if (tooDeep || chain->steps > GenericTemplateState::kMaxSteps)
    {
        LogErrorMessage(
            "generic '{}' comes back to itself {} levels deep through its own body (a pointer, value "
            "or nested type argument names it again); the limit is {}",
            { chain->name, std::to_string(tooDeep ? chain->grown : chain->steps),
              std::to_string(tooDeep ? maxGrown : GenericTemplateState::kMaxSteps) });
        return false;
    }
    LogErrorMessage(
        "generic '{}' comes back to itself with ever longer type arguments ({} characters now); "
        "the limit is {}",
        { chain->name, std::to_string(chain->longest),
          std::to_string(GenericTemplateState::kMaxGrownLength) });
    return false;
}

void LLVMBackend::LogError(const std::string& message) const
{
        std::string text = cflat_cinterop::DemangleGeneratedCflatStructNames(message);
        for (auto at = text.find("__coalesce"); at != std::string::npos; at = text.find("__coalesce", at + 1))
        {
            size_t end = at + 10;
            while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) ++end;
            auto found = coalesceDiagnosticNames_.find(text.substr(at, end - at));
            if (found != coalesceDiagnosticNames_.end()) text.replace(at, end - at, found->second);
        }
        EmitError(text);
}

void LLVMBackend::ReportVariadicDiagnostics(
    const std::vector<VariadicDiagnostic>& diagnostics) const
{
        if (diagnostics.empty()) return;
        auto* self = const_cast<LLVMBackend*>(this);
        auto report = [&](const VariadicDiagnostic& diagnostic) {
            self->SetSourceLocation(diagnostic.line, diagnostic.column);
            if (!diagnostic.englishTemplate.empty())
                LogErrorMessage(diagnostic.englishTemplate, diagnostic.arguments);
            else
                LogError(diagnostic.message);
        };
        if (!expectedError.empty())
        {
            auto expected = std::find_if(diagnostics.begin(), diagnostics.end(), [&](const auto& d) {
                const std::string& text = d.expectedText.empty() ? d.message : d.expectedText;
                return text.find(expectedError) != std::string::npos;
            });
            report(expected == diagnostics.end() ? diagnostics.front() : *expected);
        }

        const bool wasBatchMode = batchMode_;
        self->batchMode_ = true;
        std::optional<CompilerAbortException> firstError;
        try
        {
            for (const auto& diagnostic : diagnostics)
            {
                try
                {
                    report(diagnostic);
                }
                catch (const CompilerAbortException& error)
                {
                    if (!firstError.has_value()) firstError = error;
                }
            }
        }
        catch (...)
        {
            self->batchMode_ = wasBatchMode;
            throw;
        }
        self->batchMode_ = wasBatchMode;
        if (!firstError.has_value()) return;
        self->SetSourceLocation(firstError->line, firstError->column);
        if (diagnosticSink_ != nullptr)
            throw *firstError;
        FailCompilation(firstError->message);
}

void LLVMBackend::LogRawError(const std::string& message) const
{
        EmitError(cflat_cinterop::DemangleGeneratedCflatStructNames(message));
}

void LLVMBackend::LogErrorNoPosition(const std::string& message) const
{
        EmitError(cflat_cinterop::DemangleGeneratedCflatStructNames(message), {}, /*positioned*/ false);
}

bool LLVMBackend::ReportArrayViewInstantiationFailure(const std::string& formedType) const
{
        const auto& origin = gts.activeInstantiationOrigin;
        if (!origin.valid) return false;
        // Only the substituted argument itself ('int[]') or a pointer built from it ('int[]*')
        // belongs to the argument; anything else is an unrelated missing type in the body.
        const std::string* view = nullptr;
        for (const auto& arg : origin.viewArgs)
            if (formedType == arg || formedType == arg + "*") view = &arg;
        if (view == nullptr) return false;

        ReportingFileScope scope(const_cast<LLVMBackend*>(this), origin.file, origin.line, origin.column);
        LogErrorMessage("'{}' cannot be a type argument of '{}': instantiating the body "
                        "forms '{}', which is not a valid type",
                        { *view, origin.templateName, formedType });
        return true;
    }

std::string LLVMBackend::TemplateBodyFileName(const antlr4::ParserRuleContext* tmpl)
{
        if (tmpl == nullptr || tmpl->getStart() == nullptr || tmpl->getStart()->getInputStream() == nullptr)
            return {};
        const std::string& path = tmpl->getStart()->getInputStream()->getSourceName();
        // Main-file and unnamed streams carry no path ("<empty>" or blank).
        if (path.empty() || path.front() == '<') return {};
        return std::filesystem::path(path).filename().string();
}

std::string LLVMBackend::TemplateInstantiationNote(const std::string& templateName,
    const std::vector<std::string>& typeArgs, const std::string& file, size_t line, size_t column) const
{
        std::string spelled = templateName + "<";
        for (size_t i = 0; i < typeArgs.size(); ++i)
            spelled += (i == 0 ? "" : ", ") + SpellType(*this, TypeAndValue{ .TypeName = typeArgs[i] });
        spelled += ">";
        return std::format(" (in '{}' instantiated at {}({},{}))", spelled, file, line, column);
}

void LLVMBackend::EmitError(std::string message, const std::string& sourceMessage, bool positioned) const
{
        ++emitErrorCount_;
        // Speculative compile-time evaluation: swallow the diagnostic and unwind. The construct
        // is re-evaluated for real later, where the diagnostic (if any) fires normally.
        if (suppressErrors_)
            throw SpeculativeEvalAbort{};
        if (lambdaRefusalFns_ != nullptr && lambdaRefusalFns_->contains(currentFunction))
        {
            lambdaRefusal_ = sourceMessage.empty() ? message : sourceMessage;
            throw SpeculativeEvalAbort{};
        }
        // A diagnostic located in a template body from another file names the instantiation on its
        // headline. Re-attributed diagnostics point at the user's file and get no note.
        std::string instantiationNote;
        const auto& activeOrigin = gts.activeInstantiationOrigin;
        if (positioned && activeOrigin.valid && !activeOrigin.bodyFile.empty()
            && sourceFileName == activeOrigin.bodyFile)
            instantiationNote = activeOrigin.note;
        if (positioned) instantiationNote += constructedFieldNote_;
        if (!instantiationNote.empty())
        {
            const size_t headlineEnd = message.find('\n');
            message.insert(headlineEnd == std::string::npos ? message.size() : headlineEnd, instantiationNote);
        }
        // A fragment-lowered diagnostic reports at its original argument. EmitError always throws
        // or exits, so the location it leaves in currentLine/currentColumn is never read again.
        if (fragmentDiagnosticAnchor_.active && fragmentDiagnosticAnchor_.file == sourceFileName)
        {
            auto* self = const_cast<LLVMBackend*>(this);
            self->currentLine = fragmentDiagnosticAnchor_.line;
            self->currentColumn = fragmentDiagnosticAnchor_.column;
        }
        // A diagnostic inside a macro expansion reports the call that expanded it: the generated
        // body is parsed with its own line numbers, so its tokens never name the use site.
        if (positioned && gts.activeInstantiationOrigin.valid
            && gts.activeInstantiationOrigin.macroExpansion)
        {
            auto* self = const_cast<LLVMBackend*>(this);
            self->sourceFileName = gts.activeInstantiationOrigin.file;
            self->currentLine = gts.activeInstantiationOrigin.line;
            self->currentColumn = gts.activeInstantiationOrigin.column;
        }
        // An expect_error match is not a real diagnostic - test it before the sink dispatch so it
        // never reaches the editor as a live error, nor aborts LSP analysis of the rest of the file.
        std::string matchWithNote;
        if (!sourceMessage.empty() && !instantiationNote.empty())
        {
            matchWithNote = sourceMessage;
            const size_t headlineEnd = matchWithNote.find('\n');
            matchWithNote.insert(headlineEnd == std::string::npos ? matchWithNote.size() : headlineEnd,
                instantiationNote);
        }
        const std::string& matchMessage = !matchWithNote.empty() ? matchWithNote
            : sourceMessage.empty() ? message : sourceMessage;
        bool isExpectedMatch = !expectedError.empty()
            && matchMessage.find(expectedError) != std::string::npos;
        if (isExpectedMatch && !suppressFileScopeExpectationMatch_)
            const_cast<LLVMBackend*>(this)->MarkFileScopeExpectationMatched();
        // The expectation that caught its error drops the #8 entries it owns.
        if (isExpectedMatch)
            const_cast<LLVMBackend*>(this)->DiscardExpectScopeEntries(activeExpectScope_);
        if (diagnosticSink_)
        {
            if (isExpectedMatch)
                throw ExpectedErrorReceived{};
            // LSP mode: cout is redirected to stderr and would duplicate the diagnostic already
            // sent to the client over the sink. Don't echo.
            diagnosticSink_(sourceFileName, currentLine, currentColumn, message, 1);
            throw CompilerAbortException{ message, sourceFileName, currentLine, currentColumn };
        }
        if (quietExpectedError_ && isExpectedMatch)
            throw ExpectedErrorReceived{};
        NotePrintedDiagnostic(positioned ? std::format("{}({},{}): {}", sourceFileName, currentLine,
                                                       currentColumn, message) : message);
        std::cout << printedDiagnostics_.back() << "\n";
        if (!expectedError.empty())
        {
            if (isExpectedMatch)
            {
                NotePrintedDiagnostic("PASS: expected error received");
                std::cout << "PASS: expected error received\n";
                throw ExpectedErrorReceived{};
            }
            std::cout << std::format("FAIL: expected error '{}' but got '{}'\n", expectedError, message);
            FailCompilation(message);
        }
        FailCompilation(message);
    }

[[noreturn]] void LLVMBackend::FailCompilation(const std::string& message) const
{
        if (batchMode_)
            throw CompilerAbortException{ message, sourceFileName, currentLine, currentColumn };
        // exit() skips ~LLVMBackend; a disk-cache worker must not outlive static teardown.
        const_cast<LLVMBackend*>(this)->JoinCHeaderDiskCacheWriters();
        if (cxxDemandRetryFail_) std::exchange(const_cast<LLVMBackend*>(this)->cxxDemandRetryFail_, nullptr)();
        exit(1);
    }

void LLVMBackend::LogWarning(std::string message) const
{
        if (diagnosticSink_)
        {
            // LSP mode: route through the sink so warnings appear in the editor,
            // not just on stderr where they were invisible.
            diagnosticSink_(sourceFileName, currentLine, currentColumn, message, 2);
            return;
        }
        std::cout << std::format("{}({},{}): warning: {}\n", sourceFileName, currentLine, currentColumn, message);
    }

bool LLVMBackend::FieldSatisfiesThreadDiscipline(const TypeAndValue& field) const
{
        if (!field.Rare.get().GuardedBy.empty())
            return true;
        if (xthreadScanLevel_ < 3 && field.TypeName.rfind("atomic", 0) == 0)
            return true;
        return false;
    }

void LLVMBackend::SetTypeAnnotations(const std::string& name, std::vector<AnnotationValue> anns)
{
        if (anns.empty()) typeAnnotations_.erase(name);
        else typeAnnotations_[name] = std::move(anns);
    }

const LLVMBackend::AnnotationValue* LLVMBackend::FindTypeAnnotation(const std::string& name, const std::string& annName) const
{
        auto it = typeAnnotations_.find(name);
        if (it == typeAnnotations_.end()) return nullptr;
        for (const auto& a : it->second)
            if (a.Name == annName) return &a;
        return nullptr;
    }

bool LLVMBackend::HasTypeAnnotation(const std::string& name, const std::string& annName) const
{
        return FindTypeAnnotation(name, annName) != nullptr;
    }

std::string LLVMBackend::GetTypeAnnotationArg(const std::string& name, const std::string& annName) const
{
        auto* a = FindTypeAnnotation(name, annName);
        return a ? a->Value : std::string{};
    }

void LLVMBackend::RestoreFileScopeExpectedError()
{
        expectErrorStack_.clear();
        activeExpectScope_ = 0;
        expectedErrorScopeFunction_ = nullptr;
        activeExpectPosition_ = {};
        if (!fileScopeExpectationFrames_.empty())
        {
            const auto& frame = fileScopeExpectationFrames_.back();
            if (frame.UsesExpectScope)
            {
                if (frame.ActiveIndex < frame.Messages.size() && !frame.Matched[frame.ActiveIndex])
                    expectedError = frame.Messages[frame.ActiveIndex];
                else
                    expectedError = frame.ParentExpected;
            }
            else if (frame.ActiveIndex < frame.Messages.size() && !frame.Matched[frame.ActiveIndex])
            {
                fileScopeExpectedError_ = frame.Messages[frame.ActiveIndex];
                expectedError = fileScopeExpectedError_;
            }
            else
            {
                fileScopeExpectedError_.clear();
                expectedError.clear();
            }
        }
        else
            expectedError = fileScopeExpectedError_;
        expectedErrorScopeDepth = SIZE_MAX;
    }

llvm::DIFile* LLVMBackend::GetDIFileForCurrentSource()
{
        if (!diBuilder) return nullptr;
        const std::string& p = currentSourceFilePath_;
        if (p.empty()) return diFile;
        auto it = diFileCache_.find(p);
        if (it != diFileCache_.end()) return it->second;
        // Split path into directory + filename manually to avoid needing <filesystem>
        // in this header.
        size_t slash = p.find_last_of("/\\");
        std::string fname = (slash == std::string::npos) ? p : p.substr(slash + 1);
        std::string dir   = (slash == std::string::npos) ? std::string() : p.substr(0, slash);
        auto* f = diBuilder->createFile(fname, dir);
        diFileCache_[p] = f;
        return f;
    }

llvm::Function* LLVMBackend::createFunctionProto(const std::string& name, llvm::FunctionType* returnType)
{
        auto fn = llvm::Function::Create(returnType, llvm::Function::ExternalLinkage, name, *module);

        // CFlat treats null pointer dereferences as defined behavior (hardware fault -> SEH).
        // NullPointerIsValid prevents instcombine from removing null loads/stores as UB.
        fn->addFnAttr(llvm::Attribute::NullPointerIsValid);

        return fn;
    }

void LLVMBackend::SetVariableRefCountStorage(const std::string& varName, llvm::Value* refStorage)
{
        for (auto& frame : stackNamedVariable)
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::RefCountStorage, refStorage);
                if (refStorage != nullptr) rawOwnerEscapeCounts_[(*it).Storage] = refStorage;
                return;
            }
        }
    }

// Set or CLEAR the `new T[n]` provenance of a raw pointer local. Clearing on any other source is
// the point: a stale-positive flag costs a copy, a stale-negative one would be a use-after-free.
void LLVMBackend::SetVariableRawNewArray(const std::string& varName, bool value,
                                         llvm::Value* rawArrayLength)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).AllocatedByRawNewArray = value;
                if (value) (*it).IsCoreUniqueRelease = false;
                StoreRawArrayLength((*it), rawArrayLength);
                return;
            }
            auto* argIt = frame.FindVisibleArgument(varName);
            if (argIt != nullptr)
            {
                (*argIt).AllocatedByRawNewArray = value;
                if (value) (*argIt).IsCoreUniqueRelease = false;
                StoreRawArrayLength((*argIt), rawArrayLength);
                return;
            }
        }
    }

// The reassignment twin of ParseDeclaration consuming lastAllocAlignment. Without it a local
// first assigned AFTER its declaration froze at alignment 0 and freed an over-aligned block
// through plain `operator delete`, which corrupts the heap.
void LLVMBackend::SetVariableAllocAlignment(const std::string& varName, uint64_t allocAlign)
{
        if (varName.empty() || allocAlign == 0) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).AllocAlignment = std::max((*it).AllocAlignment, allocAlign);
                return;
            }
        }
    }

llvm::Value* LLVMBackend::LoadRawArrayLength(const NamedVariable& namedVar)
{
        auto* i64Ty = builder->getInt64Ty();
        if (namedVar.RawArrayLengthStorage != nullptr)
            return builder->CreateLoad(i64Ty, namedVar.RawArrayLengthStorage, "raw_array_count");
        llvm::Value* count = namedVar.RarePtrs.get().RawArrayLength;
        if (count == nullptr) count = RawArrayCountOf(namedVar.Primary);
        return count != nullptr ? Upconvert(count, i64Ty) : nullptr;
    }

void LLVMBackend::StoreRawArrayLength(const NamedVariable& namedVar, llvm::Value* rawArrayLength)
{
        if (namedVar.RawArrayLengthStorage == nullptr) return;
        auto* count = rawArrayLength != nullptr
            ? Upconvert(rawArrayLength, builder->getInt64Ty())
            : builder->getInt64(-1);
        builder->CreateStore(count, namedVar.RawArrayLengthStorage);
    }

llvm::Value* LLVMBackend::LoadPointeeRawArrayLength(const NamedVariable& namedVar)
{
        auto* i64Ty = builder->getInt64Ty();
        llvm::Value* storage = namedVar.PointeeRawArrayLengthStorage;
        if (storage == nullptr && namedVar.Storage != nullptr)
            if (const auto* binding = FindVariableByStorage(namedVar.Storage))
                storage = binding->PointeeRawArrayLengthStorage;
        if (storage != nullptr)
            return builder->CreateLoad(i64Ty, storage,
                "pointee_raw_array_count");
        llvm::Value* count = namedVar.RarePtrs.get().PointeeRawArrayLength;
        if (count == nullptr && namedVar.TypeAndValue.PointerDepth > 1
            && !namedVar.TypeAndValue.IsArrayView)
            if (const auto* result = FindRawArrayResult(namedVar.Primary); result != nullptr)
                count = result->PointeeCount;
        return count != nullptr ? Upconvert(count, i64Ty) : nullptr;
}

void LLVMBackend::StorePointeeRawArrayLength(const NamedVariable& namedVar,
        llvm::Value* rawArrayLength)
{
        if (namedVar.PointeeRawArrayLengthStorage == nullptr) return;
        auto* count = rawArrayLength != nullptr
            ? Upconvert(rawArrayLength, builder->getInt64Ty())
            : builder->getInt64(-1);
        builder->CreateStore(count, namedVar.PointeeRawArrayLengthStorage);
}

bool LLVMBackend::HasRawNewArrayProvenance(const NamedVariable& namedVar) const
{
        return namedVar.AllocatedByRawNewArray
            && (namedVar.RarePtrs.get().RawArrayLength != nullptr || namedVar.RawArrayLengthStorage != nullptr)
            && !namedVar.TypeAndValue.IsMove;
    }

void LLVMBackend::EnterOwnershipControlRegion(uint8_t frameKind)
{
        ownFlagControlPath_.push_back(nextOwnFlagControlFrameId_++);
        ownFlagControlKind_.push_back(frameKind);
        if (frameKind & OwnFlagLoopFrame)
        {
            OwnFlagLoopReownFrame frame;
            frame.entrySnapshot = ownFlagDefinitelyReowned_;
            frame.entryAssigned = loopIterationAssigned_;
            // Each loop tracks its own iteration; the enclosing state comes back on leave.
            loopIterationAssigned_.clear();
            frame.isDoWhile = (frameKind & OwnFlagDoWhileFrame) != 0;
            frame.hasIncrement = (frameKind & OwnFlagLoopIncrementFrame) != 0;
            frame.scopeDepth = stackNamedVariable.size();
            frame.function = builder->GetInsertBlock() != nullptr
                ? builder->GetInsertBlock()->getParent() : nullptr;
            ownFlagLoopReownSnapshots_.push_back(std::move(frame));
        }
}

void LLVMBackend::LeaveOwnershipControlRegion()
{
        if (ownFlagControlPath_.empty()) return;
        if ((ownFlagControlKind_.back() & OwnFlagLoopFrame)
            && !ownFlagLoopReownSnapshots_.empty())
        {
            const auto& frame = ownFlagLoopReownSnapshots_.back();
            const auto borrowedExitSources = frame.borrowedExitSources;
            loopIterationAssigned_ = frame.entryAssigned;
            if (frame.isDoWhile && frame.hasExitAssigned)
                loopIterationAssigned_.insert(frame.exitAssignedIntersection.begin(),
                                              frame.exitAssignedIntersection.end());
            if (frame.isDoWhile && frame.hasExitState)
            {
                ownFlagDefinitelyReowned_ = frame.exitIntersection;
                for (auto& scope : stackNamedVariable)
                    for (auto& entry : scope.namedVariable)
                    {
                        auto& namedVar = entry.second;
                        if (namedVar.OwnFlagMayBeFalse && namedVar.Storage != nullptr
                            && frame.exitIntersection.contains(namedVar.Storage))
                        {
                            namedVar.OwnFlagMayBeFalse = false;
                            if (namedVar.RareFields.engaged()) namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath.clear();
                        }
                    }
            }
            else
            {
                for (auto it = ownFlagDefinitelyReowned_.begin(); it != ownFlagDefinitelyReowned_.end();)
                {
                    if (!frame.entrySnapshot.contains(*it)) it = ownFlagDefinitelyReowned_.erase(it);
                    else ++it;
                }
            }
            ownFlagLoopReownSnapshots_.pop_back();
            // Order-free: each storage only updates the variables bound to that storage.
            for (const auto& [storage, origin] : borrowedExitSources)
            {
                const bool reachesOuterSink = std::ranges::any_of(ownFlagLoopReownSnapshots_,
                    [&](const auto& outerFrame) {
                        return std::ranges::any_of(outerFrame.uniqueOwnerSinks,
                            [&](const auto& sink) { return sink.Storage == storage; })
                            || std::ranges::any_of(outerFrame.moveOwnerSinks,
                                [&](const auto& sink) { return sink.Storage == storage; });
                    });
                if (!reachesOuterSink) continue;
                for (auto& scope : stackNamedVariable)
                {
                    auto applyBorrow = [&](auto& variables) {
                        for (auto& [name, namedVar] : variables)
                            if (namedVar.Storage == storage)
                            {
                                namedVar.IsBorrowed = true;
                                if (!origin.empty()) namedVar.BorrowedOrigin = origin;
                                namedVar.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::AssignBorrowBlock, builder->GetInsertBlock());
                                assignBorrowLoopDepth_[storage] = ownFlagLoopReownSnapshots_.size();
                            }
                    };
                    applyBorrow(scope.functionArgument);
                    applyBorrow(scope.namedVariable);
                }
            }
        }
        ownFlagControlPath_.pop_back();
        ownFlagControlKind_.pop_back();
}

void LLVMBackend::RecordOwnFlagLoopExitState()
{
        if (ownFlagLoopReownSnapshots_.empty()) return;
        auto& frame = ownFlagLoopReownSnapshots_.back();
        if (!frame.isDoWhile) return;

        auto state = SaveOwnFlagJoinState();
        if (!frame.hasExitAssigned)
        {
            frame.exitAssignedIntersection = state.loopIterationAssigned;
            frame.hasExitAssigned = true;
        }
        else
        {
            for (auto it = frame.exitAssignedIntersection.begin();
                 it != frame.exitAssignedIntersection.end();)
            {
                if (!state.loopIterationAssigned.contains(*it))
                    it = frame.exitAssignedIntersection.erase(it);
                else ++it;
            }
        }
        if (!frame.hasExitState)
        {
            frame.exitIntersection = std::move(state.definitelyReowned);
            frame.hasExitState = true;
            return;
        }
        for (auto it = frame.exitIntersection.begin(); it != frame.exitIntersection.end();)
        {
            if (!state.definitelyReowned.contains(*it)) it = frame.exitIntersection.erase(it);
            else ++it;
        }
}

void LLVMBackend::RecordOwnFlagLoopBreakState()
{
        if (ownFlagLoopReownSnapshots_.empty()) return;
        auto& frame = ownFlagLoopReownSnapshots_.back();
        for (const auto& sink : frame.uniqueOwnerSinks)
        {
            const auto* live = FindVariableByStorage(sink.Storage);
            if (live != nullptr && (live->IsBorrowed || live->IsAliasBorrow
                || live->TypeAndValue.IsAlias || live->BorrowsOwnedElement
                || LoopSinkSourceMayBorrowAddress(*live)))
                frame.borrowedExitSources.try_emplace(sink.Storage, BorrowedSourceDiagnosticName(*live));
        }
        for (const auto& sink : frame.moveOwnerSinks)
        {
            const auto* live = FindVariableByStorage(sink.Storage);
            if (live != nullptr && (live->IsBorrowed || live->IsAliasBorrow
                || live->TypeAndValue.IsAlias || live->BorrowsOwnedElement
                || LoopSinkSourceMayBorrowAddress(*live)))
                frame.borrowedExitSources.try_emplace(sink.Storage, BorrowedSourceDiagnosticName(*live));
        }
        for (size_t i = 0; i + 1 < ownFlagLoopReownSnapshots_.size(); ++i)
        {
            const auto& outerFrame = ownFlagLoopReownSnapshots_[i];
            auto captureOuterSinkBorrow = [&](const auto& sinks) {
                for (const auto& sink : sinks)
                {
                    const auto* live = FindVariableByStorage(sink.Storage);
                    if (live != nullptr && (live->IsBorrowed || live->IsAliasBorrow
                        || live->TypeAndValue.IsAlias || live->BorrowsOwnedElement
                        || LoopSinkSourceMayBorrowAddress(*live)))
                        frame.borrowedExitSources.try_emplace(sink.Storage, BorrowedSourceDiagnosticName(*live));
                }
            };
            captureOuterSinkBorrow(outerFrame.uniqueOwnerSinks);
            captureOuterSinkBorrow(outerFrame.moveOwnerSinks);
        }
}

void LLVMBackend::RecordOwnFlagLoopContinueState()
{
        if (ownFlagLoopReownSnapshots_.empty()) return;
        auto& storages = ownFlagLoopReownSnapshots_.back().borrowedContinueStorages;
        auto& mayBorrowSources = ownFlagLoopReownSnapshots_.back().mayBorrowContinueSources;
        auto recordBorrowed = [&](const auto& variables) {
            for (const auto& entry : variables)
            {
                const auto& namedVar = entry.second;
                if (namedVar.Storage != nullptr && LoopSinkSourceMayBorrowAddress(namedVar))
                    mayBorrowSources.insert(namedVar.Storage);
                if (namedVar.Storage != nullptr && namedVar.IsBorrowed
                    && namedVar.RarePtrs.get().AssignBorrowBlock != nullptr)
                    storages.insert(namedVar.Storage);
            }
        };
        for (const auto& scope : stackNamedVariable)
        {
            recordBorrowed(scope.namedVariable);
            recordBorrowed(scope.functionArgument);
        }
}

LLVMBackend::OwnFlagJoinSnapshot LLVMBackend::SaveOwnFlagJoinState()
{
        OwnFlagJoinSnapshot state;
        std::unordered_set<const llvm::Value*> activeViewSlots;
        // Scope depth where the innermost loop began; deeper frames hold per-iteration slots.
        const size_t iterationDepth = ownFlagLoopReownSnapshots_.empty()
            ? stackNamedVariable.size() : ownFlagLoopReownSnapshots_.back().scopeDepth;
        auto saveOne = [&](const NamedVariable& namedVar, size_t frameIndex) {
            if (namedVar.Storage == nullptr) return;
            const bool isLoopSinkSource = std::ranges::any_of(ownFlagLoopReownSnapshots_,
                [&](const auto& loop) {
                    return std::ranges::any_of(loop.uniqueOwnerSinks, [&](const auto& sink) {
                        return sink.Storage == namedVar.Storage;
                    }) || std::ranges::any_of(loop.moveOwnerSinks, [&](const auto& sink) {
                        return sink.Storage == namedVar.Storage;
                    });
                });
            if (isLoopSinkSource)
                state.borrowProvenance[namedVar.Storage] = {
                    namedVar.IsBorrowed, namedVar.IsAliasBorrow, namedVar.TypeAndValue.IsAlias,
                    namedVar.BorrowsOwnedElement, namedVar.BorrowedThroughField,
                    namedVar.BorrowedUniqueFieldViaCall, namedVar.BorrowsOwningLocal,
                    namedVar.OwningLocalBorrowAfterRebind,
                    namedVar.PointerRebound, namedVar.MayPointToBorrowedAddress,
                    namedVar.RarePtrs.get().OwningLocalStorage, namedVar.BorrowedOrigin,
                    namedVar.RareFields.get().BorrowedUniqueField, namedVar.RareFields.get().OwningLocalOrigin };
            if (namedVar.OwnFlagMayBeFalse)
                state.mayBeFalsePaths[namedVar.Storage] = namedVar.RareFields.get().OwnFlagMayBeFalseControlPath;
            if (namedVar.TypeAndValue.IsArrayView
                && llvm::isa<llvm::AllocaInst>(namedVar.Storage) && namedVar.FieldName.empty())
            {
                activeViewSlots.insert(namedVar.Storage);
                // Owned on this arm without a re-own event (an owning declaration): a re-own
                // on the other arm then agrees; a borrowed declaration is not owned.
                if (namedVar.IsOwning && !namedVar.OwnFlagMayBeFalse)
                {
                    state.ownedViewSlots.insert(namedVar.Storage);
                    if (frameIndex >= iterationDepth)
                        state.iterationOwnedViewSlots.insert(namedVar.Storage);
                }
            }
        };
        for (size_t frameIndex = 0; frameIndex < stackNamedVariable.size(); ++frameIndex)
        {
            const auto& frame = stackNamedVariable[frameIndex];
            for (const auto& [name, namedVar] : frame.functionArgument) saveOne(namedVar, frameIndex);
            for (const auto& [name, namedVar] : frame.namedVariable) saveOne(namedVar, frameIndex);
        }
        llvm::Function* activeFunction = builder != nullptr && builder->GetInsertBlock() != nullptr
            ? builder->GetInsertBlock()->getParent() : nullptr;
        for (const auto& viewState : nonLocalViewOwnershipStates_)
            if (viewState.Function == activeFunction) state.nonLocalViews.push_back(viewState);
        state.loopIterationAssigned = loopIterationAssigned_;
        for (auto it = ownFlagDefinitelyReowned_.begin(); it != ownFlagDefinitelyReowned_.end();)
        {
            if (activeViewSlots.contains(*it))
            {
                state.definitelyReowned.insert(*it);
                ++it;
            }
            else it = ownFlagDefinitelyReowned_.erase(it);
        }
        return state;
}

void LLVMBackend::RestoreOwnFlagJoinState(const OwnFlagJoinSnapshot& state)
{
        auto restoreOne = [&](NamedVariable& namedVar) {
            if (namedVar.Storage == nullptr) return;
            auto borrow = state.borrowProvenance.find(namedVar.Storage);
            if (borrow != state.borrowProvenance.end())
            {
                namedVar.IsBorrowed = borrow->second.IsBorrowed;
                namedVar.IsAliasBorrow = borrow->second.IsAliasBorrow;
                namedVar.TypeAndValue.IsAlias = borrow->second.IsTypeAlias;
                namedVar.BorrowsOwnedElement = borrow->second.BorrowsOwnedElement;
                namedVar.BorrowedThroughField = borrow->second.BorrowedThroughField;
                namedVar.BorrowedUniqueFieldViaCall = borrow->second.BorrowedUniqueFieldViaCall;
                namedVar.BorrowsOwningLocal = borrow->second.BorrowsOwningLocal;
                namedVar.OwningLocalBorrowAfterRebind = borrow->second.OwningLocalBorrowAfterRebind;
                namedVar.PointerRebound = borrow->second.PointerRebound;
                namedVar.MayPointToBorrowedAddress = borrow->second.MayPointToBorrowedAddress;
                namedVar.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::OwningLocalStorage, borrow->second.OwningLocalStorage);
                namedVar.BorrowedOrigin = borrow->second.BorrowedOrigin;
                if (!borrow->second.BorrowedUniqueField.empty() || namedVar.RareFields.engaged())
                    namedVar.RareFields.mut().BorrowedUniqueField = borrow->second.BorrowedUniqueField;
                if (!borrow->second.OwningLocalOrigin.empty() || namedVar.RareFields.engaged())
                    namedVar.RareFields.mut().OwningLocalOrigin = borrow->second.OwningLocalOrigin;
            }
            auto it = state.mayBeFalsePaths.find(namedVar.Storage);
            namedVar.OwnFlagMayBeFalse = it != state.mayBeFalsePaths.end();
            if (it != state.mayBeFalsePaths.end())
            {
                if (!it->second.empty() || namedVar.RareFields.engaged())
                    namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath = it->second;
            }
            else if (namedVar.RareFields.engaged())
                namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath.clear();
        };
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [name, namedVar] : frame.functionArgument) restoreOne(namedVar);
            for (auto& [name, namedVar] : frame.namedVariable) restoreOne(namedVar);
        }
        llvm::Function* activeFunction = builder != nullptr && builder->GetInsertBlock() != nullptr
            ? builder->GetInsertBlock()->getParent() : nullptr;
        std::vector<NonLocalViewOwnershipState> branchCreatedViews;
        for (const auto& current : nonLocalViewOwnershipStates_)
        {
            if (current.Function != activeFunction) continue;
            const bool presentInSnapshot = std::ranges::any_of(state.nonLocalViews,
                [&](const auto& saved) {
                    return saved.Function == current.Function
                        && SameNonLocalViewStorage(saved.Storage, current.Storage);
                });
            if (!presentInSnapshot) branchCreatedViews.push_back(current);
        }
        std::erase_if(nonLocalViewOwnershipStates_,
            [&](const auto& current) { return current.Function == activeFunction; });
        for (const auto& viewState : state.nonLocalViews)
            if (viewState.Function == activeFunction)
                nonLocalViewOwnershipStates_.push_back(viewState);
        nonLocalViewOwnershipStates_.insert(nonLocalViewOwnershipStates_.end(),
            branchCreatedViews.begin(), branchCreatedViews.end());
        ownFlagDefinitelyReowned_ = state.definitelyReowned;
        loopIterationAssigned_ = state.loopIterationAssigned;
}

LLVMBackend::OwnFlagJoinSnapshot LLVMBackend::MergeOwnFlagJoinStates(
        const OwnFlagJoinSnapshot& first, const OwnFlagJoinSnapshot& second,
        bool keepMayBeFalse) const
{
        OwnFlagJoinSnapshot merged;
        std::unordered_set<const llvm::Value*> borrowStorages;
        for (const auto& [storage, borrow] : first.borrowProvenance) borrowStorages.insert(storage);
        for (const auto& [storage, borrow] : second.borrowProvenance) borrowStorages.insert(storage);
        // Order-free: the result is a map keyed by storage.
        for (const auto* storage : borrowStorages)
        {
            const auto firstIt = first.borrowProvenance.find(storage);
            const auto secondIt = second.borrowProvenance.find(storage);
            const OwnFlagJoinSnapshot::BorrowProvenance empty;
            const auto& a = firstIt == first.borrowProvenance.end() ? empty : firstIt->second;
            const auto& b = secondIt == second.borrowProvenance.end() ? empty : secondIt->second;
            auto borrow = a;
            borrow.IsBorrowed = a.IsBorrowed || b.IsBorrowed;
            borrow.IsAliasBorrow = a.IsAliasBorrow || b.IsAliasBorrow;
            borrow.IsTypeAlias = a.IsTypeAlias || b.IsTypeAlias;
            borrow.BorrowsOwnedElement = a.BorrowsOwnedElement || b.BorrowsOwnedElement;
            borrow.BorrowedThroughField = a.BorrowedThroughField || b.BorrowedThroughField;
            borrow.BorrowedUniqueFieldViaCall = a.BorrowedUniqueFieldViaCall || b.BorrowedUniqueFieldViaCall;
            borrow.BorrowsOwningLocal = a.BorrowsOwningLocal || b.BorrowsOwningLocal;
            borrow.OwningLocalBorrowAfterRebind = a.OwningLocalBorrowAfterRebind
                || b.OwningLocalBorrowAfterRebind;
            borrow.PointerRebound = a.PointerRebound || b.PointerRebound;
            borrow.MayPointToBorrowedAddress = a.MayPointToBorrowedAddress
                || b.MayPointToBorrowedAddress;
            if (a.OwningLocalStorage != b.OwningLocalStorage)
                borrow.OwningLocalStorage = a.BorrowsOwningLocal
                    ? a.OwningLocalStorage : b.OwningLocalStorage;
            if (borrow.BorrowedOrigin.empty()) borrow.BorrowedOrigin = b.BorrowedOrigin;
            if (borrow.BorrowedUniqueField.empty()) borrow.BorrowedUniqueField = b.BorrowedUniqueField;
            if (borrow.OwningLocalOrigin.empty()) borrow.OwningLocalOrigin = b.OwningLocalOrigin;
            merged.borrowProvenance.emplace(storage, std::move(borrow));
        }
        for (const auto* storage : first.loopIterationAssigned)
            if (second.loopIterationAssigned.contains(storage))
                merged.loopIterationAssigned.insert(storage);
        for (const auto* storage : first.definitelyReowned)
            if (second.definitelyReowned.contains(storage))
                merged.definitelyReowned.insert(storage);

        for (const auto& state : first.nonLocalViews)
        {
            auto other = std::ranges::find_if(second.nonLocalViews, [&](const auto& candidate) {
                return candidate.Function == state.Function
                    && SameNonLocalViewStorage(candidate.Storage, state.Storage);
            });
            if (other != second.nonLocalViews.end())
            {
                auto mergedState = state;
                mergedState.MayBeBorrowed = state.MayBeBorrowed || other->MayBeBorrowed;
                if (mergedState.PathKey.empty()) mergedState.PathKey = other->PathKey;
                merged.nonLocalViews.push_back(std::move(mergedState));
            }
            else
                merged.nonLocalViews.push_back(state);
        }
        for (const auto& state : second.nonLocalViews)
        {
            const bool presentInFirst = std::ranges::any_of(first.nonLocalViews,
                [&](const auto& candidate) {
                    return candidate.Function == state.Function
                        && SameNonLocalViewStorage(candidate.Storage, state.Storage);
                });
            if (!presentInFirst)
                merged.nonLocalViews.push_back(state);
        }

        const bool insideLoop = std::ranges::any_of(ownFlagControlKind_,
            [](uint8_t kind) { return (kind & OwnFlagLoopFrame) != 0; });
        std::unordered_set<const llvm::Value*> storages;
        for (const auto& [storage, path] : first.mayBeFalsePaths) storages.insert(storage);
        for (const auto& [storage, path] : second.mayBeFalsePaths) storages.insert(storage);
        storages.insert(first.definitelyReowned.begin(), first.definitelyReowned.end());
        storages.insert(second.definitelyReowned.begin(), second.definitelyReowned.end());
        storages.insert(first.ownedViewSlots.begin(), first.ownedViewSlots.end());
        storages.insert(second.ownedViewSlots.begin(), second.ownedViewSlots.end());
        // An owning declaration agrees with a re-own outside a loop, and inside one only when
        // the slot is declared in this iteration. An outer slot reaching the back-edge is not
        // modeled, so its disagreement stays conservative.
        // A slot no enclosing loop rebinds from a non-`new` value cannot carry a borrow around any
        // back-edge, so its owned declaration agrees too; an unknown name stays conservative.
        const auto loopMayRebindSlot = [&](const llvm::Value* slot) {
            const std::string name = FindVariableNameByStorage(slot);
            return name.empty() || std::ranges::any_of(ownFlagLoopReownSnapshots_,
                [&](const OwnFlagLoopReownFrame& frame) { return frame.nonNewViewAssigns.contains(name); });
        };
        const auto ownedDeclAgrees = [&](const OwnFlagJoinSnapshot& arm, const llvm::Value* slot) {
            return arm.ownedViewSlots.contains(slot)
                && (!insideLoop || arm.iterationOwnedViewSlots.contains(slot)
                    || !loopMayRebindSlot(slot));
        };
        // Order-free: the result is a map keyed by storage.
        for (const auto* storage : storages)
        {
            auto firstPath = first.mayBeFalsePaths.find(storage);
            auto secondPath = second.mayBeFalsePaths.find(storage);
            const bool firstDefinitelyReowned = first.definitelyReowned.contains(storage)
                || ownedDeclAgrees(first, storage);
            const bool secondDefinitelyReowned = second.definitelyReowned.contains(storage)
                || ownedDeclAgrees(second, storage);
            const bool ownershipDisagrees = firstDefinitelyReowned != secondDefinitelyReowned;
            const bool keepFirstMayBeFalse = keepMayBeFalse
                && firstPath != first.mayBeFalsePaths.end()
                && HasOwnershipControlFrameBetween(firstPath->second, OwnFlagLoopFrame);
            const bool keepSecondMayBeFalse = keepMayBeFalse
                && secondPath != second.mayBeFalsePaths.end()
                && HasOwnershipControlFrameBetween(secondPath->second, OwnFlagLoopFrame);
            const bool firstMayBeFalse = firstPath != first.mayBeFalsePaths.end()
                && (keepFirstMayBeFalse || !first.definitelyReowned.contains(storage));
            const bool secondMayBeFalse = secondPath != second.mayBeFalsePaths.end()
                && (keepSecondMayBeFalse || !second.definitelyReowned.contains(storage));
            if (!firstMayBeFalse && !secondMayBeFalse && !ownershipDisagrees) continue;

            std::vector<uint64_t> path;
            if (ownershipDisagrees)
                path = ownFlagControlPath_;
            else if (firstMayBeFalse && secondMayBeFalse)
            {
                path = firstPath->second;
                size_t common = 0;
                while (common < path.size() && common < secondPath->second.size()
                    && path[common] == secondPath->second[common])
                    ++common;
                path.resize(common);
            }
            else path = firstMayBeFalse ? firstPath->second : secondPath->second;
            merged.mayBeFalsePaths.emplace(storage, std::move(path));
        }
        return merged;
}

LLVMBackend::OwnFlagJoinSnapshot LLVMBackend::NormalizeOwnFlagJoinState(
        const OwnFlagJoinSnapshot& state, bool keepMayBeFalse) const
{
        return MergeOwnFlagJoinStates(state, state, keepMayBeFalse);
}

bool LLVMBackend::LoopMayRebindSlotToBorrow(const llvm::Value* slot) const
{
        if (slot == nullptr || ownFlagLoopReownSnapshots_.empty() || builder->GetInsertBlock() == nullptr)
            return false;
        const llvm::Function* current = builder->GetInsertBlock()->getParent();
        for (size_t i = 0; i < stackNamedVariable.size(); ++i)
        {
            const auto& frame = stackNamedVariable[i];
            const std::string* name = nullptr;
            for (const auto& [varName, nv] : frame.namedVariable)
                if (nv.Storage == slot) name = &varName;
            for (const auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == slot) name = &varName;
            if (name == nullptr) continue;
            return std::ranges::any_of(ownFlagLoopReownSnapshots_, [&](const OwnFlagLoopReownFrame& loop) {
                return loop.function == current && i < loop.scopeDepth && loop.borrowRebindNames.contains(*name);
            });
        }
        return false;
}

void LLVMBackend::NoteChainBorrowMiddle(const llvm::Value* value, const std::string& middle)
{
        if (value != nullptr) chainBorrowMiddleValues_[value] = middle;
}

bool LLVMBackend::ChainSlotReadsAsNamed(const NamedVariable& slotVar, const llvm::Value* chainValue) const
{
        return slotVar.IsOwning || slotVar.BorrowsOwningLocal || slotVar.OwningLocalBorrowAfterRebind
            || chainBorrowMiddleValues_.contains(chainValue);
}

std::string LLVMBackend::StoredPointerJoinOwnerKey(const NamedVariable& value) const
{
        auto* block = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        auto* function = block != nullptr ? block->getParent() : currentFunction;
        if (function == nullptr) return {};
        const auto address = [](const llvm::Value* value) {
            return std::to_string(reinterpret_cast<uintptr_t>(value));
        };
        const std::string functionKey = address(function);
        if (!value.FieldName.empty())
        {
            if (value.FieldPathRoot.empty() || value.FieldPathThroughPointer
                || value.MovePathHasDynamicIndex)
                return {};
            auto root = FindVariableStorage(value.FieldPathRoot);
            if (root.Storage == nullptr)
                root.Storage = GlobalVariableStorage(value.FieldPathRoot);
            const std::string path = FieldMoveKey(value);
            if (root.Storage == nullptr || path.empty()) return {};
            return "field:" + functionKey + ":" + address(root.Storage) + ":" + path;
        }
        if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(value.Storage))
            return "global:" + functionKey + ":" + address(global);
        return {};
}

void LLVMBackend::SetStoredPointerJoinOwner(const NamedVariable& destination,
                                             const std::string& source,
                                             const std::vector<llvm::Value*>& slots,
                                             llvm::BasicBlock* storeBlock)
{
        const std::string key = StoredPointerJoinOwnerKey(destination);
        if (key.empty()) return;
        if (source.empty() || slots.empty() || storeBlock == nullptr)
        {
            storedPointerJoinOwners_.erase(key);
            return;
        }
        storedPointerJoinOwners_[key] = { source, slots, storeBlock };
}

bool LLVMBackend::ApplyStoredPointerJoinOwner(NamedVariable& value) const
{
        if (!value.TypeAndValue.Pointer) return false;
        const std::string key = StoredPointerJoinOwnerKey(value);
        auto found = storedPointerJoinOwners_.find(key);
        if (key.empty() || found == storedPointerJoinOwners_.end()) return false;
        auto* block = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        auto* function = block != nullptr ? block->getParent() : currentFunction;
        if (function == nullptr || found->second.StoreBlock == nullptr
            || found->second.StoreBlock->getParent() != function || block == nullptr)
            return false;
        if (found->second.StoreBlock != block
            && found->second.StoreBlock != &function->getEntryBlock())
            return false;
        value.JoinKeepsOwner = true;
        if (!found->second.Source.empty() || value.RareFields.engaged())
            value.RareFields.mut().JoinKeepsOwnerSource = found->second.Source;
        if (!found->second.Slots.empty() || value.RareFields.engaged())
            value.RareFields.mut().JoinKeepsOwnerSlots = found->second.Slots;
        return true;
}

void LLVMBackend::RegisterStoredPointerJoinOwnerValue(const llvm::Value* value,
                                                         const NamedVariable& source)
{
        if (value == nullptr || !source.JoinKeepsOwner || source.RareFields.get().JoinKeepsOwnerSlots.empty()) return;
        const auto* block = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        storedPointerJoinOwnerValues_[value] = {
            source.RareFields.get().JoinKeepsOwnerSource, source.RareFields.get().JoinKeepsOwnerSlots,
            const_cast<llvm::BasicBlock*>(block), source.IsUniqueFieldAlias
                || !source.RareFields.get().BorrowedUniqueField.empty() };
}

const LLVMBackend::StoredPointerJoinOwner* LLVMBackend::FindStoredPointerJoinOwnerValue(
    const llvm::Value* value) const
{
        auto found = storedPointerJoinOwnerValues_.find(value);
        return found == storedPointerJoinOwnerValues_.end() ? nullptr : &found->second;
}

std::string LLVMBackend::ChainBorrowMiddleArmName(const llvm::Value* joined) const
{
        for (const llvm::Value* arm : JoinArmValues(joined))
            if (auto found = chainBorrowMiddleValues_.find(arm); found != chainBorrowMiddleValues_.end())
                return found->second;
        return {};
}

std::string LLVMBackend::LoopUnknownJoinArmName(const llvm::Value* joined)
{
        // A join arm reading a raw slot declared outside the loop may hold a borrow stored on the back-edge
        // (`src = p;` after the join), which no store emitted so far shows. Returns that slot's name.
        if (joined == nullptr || !joined->getType()->isPointerTy()) return {};
        for (llvm::Value* arm : JoinArmValues(joined))
        {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
            if (load == nullptr || !llvm::isa<llvm::AllocaInst>(load->getPointerOperand())) continue;
            if (!LoopMayRebindSlotToBorrow(load->getPointerOperand())) continue;
            if (TernaryArmJoinsOwning(arm, true)) continue;
            return FindVariableNameByStorage(load->getPointerOperand());
        }
        return {};
}

bool LLVMBackend::IsInsideOwnershipControlFrame(uint8_t frameKinds) const
{
        for (uint8_t kind : ownFlagControlKind_)
            if (kind & frameKinds) return true;
        return false;
}

bool LLVMBackend::HasOwnershipControlFrameBetween(const std::vector<uint64_t>& originPath,
                                                   uint8_t frameKinds) const
{
        size_t common = 0;
        while (common < originPath.size() && common < ownFlagControlPath_.size()
            && originPath[common] == ownFlagControlPath_[common])
            ++common;
        for (size_t i = common; i < ownFlagControlKind_.size(); ++i)
            if (ownFlagControlKind_[i] & frameKinds) return true;
        return false;
}

void LLVMBackend::NoteLoopViewAssignments(const std::unordered_set<std::string>& names,
                                          const std::unordered_set<std::string>& borrowRebindNames)
{
        if (ownFlagLoopReownSnapshots_.empty()) return;
        ownFlagLoopReownSnapshots_.back().nonNewViewAssigns = names;
        ownFlagLoopReownSnapshots_.back().borrowRebindNames = borrowRebindNames;
}

void LLVMBackend::RecordUniqueOwnerLoopSink(const NamedVariable& source,
        const std::string& uniqueType, const std::string& destination, bool isReset, bool isUnique)
{
        const bool isMove = source.IsExplicitMove || source.TypeAndValue.IsMove;
        const llvm::Value* sourceStorage = source.RarePtrs.get().MoveSourceStorage != nullptr
            ? source.RarePtrs.get().MoveSourceStorage : source.Storage;
        if (sourceStorage == nullptr && !source.CallerName.empty())
            sourceStorage = FindVariableStorage(source.CallerName).Storage;
        if (sourceStorage == nullptr || !source.TypeAndValue.Pointer
            || source.TypeAndValue.IsArrayView || !source.FieldName.empty()
            || !llvm::isa<llvm::AllocaInst>(sourceStorage)
            || ownFlagLoopReownSnapshots_.empty())
            return;

        size_t scopeIndex = 0;
        bool hasScope = false;
        for (size_t i = 0; i < stackNamedVariable.size() && !hasScope; ++i)
        {
            const auto& scope = stackNamedVariable[i];
            for (const auto& [name, variable] : scope.functionArgument)
                if (variable.Storage == sourceStorage)
                {
                    scopeIndex = i;
                    hasScope = true;
                    break;
                }
            if (hasScope) break;
            for (const auto& [name, variable] : scope.namedVariable)
                if (variable.Storage == sourceStorage)
                {
                    scopeIndex = i;
                    hasScope = true;
                    break;
                }
        }
        if (!hasScope) return;

        for (size_t k = 0; k < ownFlagLoopReownSnapshots_.size(); ++k)
        {
            auto& frame = ownFlagLoopReownSnapshots_[k];
            if (scopeIndex >= frame.scopeDepth) continue;
            if (AssignedSinceLoopEntry(k, sourceStorage))
                continue;
            const bool duplicate = std::ranges::any_of(frame.uniqueOwnerSinks,
                [&](const auto& sink) {
                    return sink.Storage == sourceStorage && sink.Line == currentLine
                        && sink.Column == currentColumn && sink.Destination == destination
                        && sink.IsReset == isReset && sink.IsUnique == isUnique
                        && sink.IsMove == isMove;
                });
            if (!duplicate)
                frame.uniqueOwnerSinks.push_back({ sourceStorage, uniqueType, destination,
                    isReset, isUnique, isMove, sourceFileName, currentLine, currentColumn });
        }
}

bool LLVMBackend::RetainLoopBreakBorrowState() const
{
        return std::ranges::any_of(ownFlagLoopReownSnapshots_, [](const auto& frame) {
            return std::ranges::any_of(frame.uniqueOwnerSinks, [](const auto& sink) {
                    return !sink.IsUnique || sink.IsMove;
                }) || !frame.moveOwnerSinks.empty() || !frame.nonNewViewAssigns.empty();
        });
}

bool LLVMBackend::RetainCurrentLoopBreakBorrowState() const
{
        // An enclosing loop re-enters this one after the break, so the break arm's borrow can reach the sink.
        if (ownFlagLoopReownSnapshots_.size() != 1) return false;
        const auto& frame = ownFlagLoopReownSnapshots_.back();
        return std::ranges::any_of(frame.uniqueOwnerSinks, [](const auto& sink) {
            return !sink.IsUnique || (sink.IsUnique && !sink.IsMove);
        }) || !frame.moveOwnerSinks.empty();
}

// Assigned in loop frame k's current iteration: the live set plus what each deeper loop saved on entry.
bool LLVMBackend::AssignedSinceLoopEntry(size_t frameIndex, const llvm::Value* storage) const
{
        if (loopIterationAssigned_.contains(storage)) return true;
        for (size_t k = frameIndex + 1; k < ownFlagLoopReownSnapshots_.size(); ++k)
            if (ownFlagLoopReownSnapshots_[k].entryAssigned.contains(storage)) return true;
        return false;
}

void LLVMBackend::RecordMoveOwnerLoopSink(const NamedVariable& source,
        const std::string& function, const std::string& parameter)
{
        const llvm::Value* sourceStorage = source.RarePtrs.get().MoveSourceStorage != nullptr
            ? source.RarePtrs.get().MoveSourceStorage : source.Storage;
        if (sourceStorage == nullptr || !source.TypeAndValue.Pointer
            || source.TypeAndValue.IsArrayView || source.TypeAndValue.IsFunctionPointer
            || !source.FieldName.empty() || !llvm::isa<llvm::AllocaInst>(sourceStorage)
            || ownFlagLoopReownSnapshots_.empty())
            return;

        size_t scopeIndex = 0;
        bool hasScope = false;
        for (size_t i = 0; i < stackNamedVariable.size() && !hasScope; ++i)
        {
            const auto& scope = stackNamedVariable[i];
            for (const auto& [name, variable] : scope.functionArgument)
                if (variable.Storage == sourceStorage)
                {
                    scopeIndex = i;
                    hasScope = true;
                    break;
                }
            if (hasScope) break;
            for (const auto& [name, variable] : scope.namedVariable)
                if (variable.Storage == sourceStorage)
                {
                    scopeIndex = i;
                    hasScope = true;
                    break;
                }
        }
        if (!hasScope) return;

        for (size_t k = 0; k < ownFlagLoopReownSnapshots_.size(); ++k)
        {
            auto& frame = ownFlagLoopReownSnapshots_[k];
            if (scopeIndex >= frame.scopeDepth || AssignedSinceLoopEntry(k, sourceStorage))
                continue;
            const bool duplicate = std::ranges::any_of(frame.moveOwnerSinks,
                [&](const auto& sink) {
                    return sink.Storage == sourceStorage && sink.Line == currentLine
                        && sink.Column == currentColumn && sink.Function == function
                        && sink.Parameter == parameter;
                });
            if (!duplicate)
                frame.moveOwnerSinks.push_back({ sourceStorage, parameter, function,
                    sourceFileName, currentLine, currentColumn });
        }
}

void LLVMBackend::ReanchorOwnFlagJoinsOutOf(uint8_t targetKinds)
{
        // Depth = path length through the innermost target frame; no such frame leaves joins alone.
        size_t depth = 0;
        for (size_t i = ownFlagControlKind_.size(); i-- > 0;)
            if (ownFlagControlKind_[i] & targetKinds) { depth = i + 1; break; }
        if (depth == 0) return;
        for (auto& frame : stackNamedVariable)
            for (auto& entry : frame.namedVariable)
            {
                auto& namedVar = entry.second;
                const auto& joinPath = namedVar.RareFields.get().OwnFlagMayBeFalseControlPath;
                // Only joins made inside the target frame (path prefix) move; a join before it is untouched.
                if (!namedVar.OwnFlagMayBeFalse || joinPath.size() < depth
                    || !std::equal(ownFlagControlPath_.begin(), ownFlagControlPath_.begin() + depth,
                                   joinPath.begin()))
                    continue;
                namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath.resize(depth - 1);
            }
}

bool LLVMBackend::IsOutsideOwnFlagControlPath(const NamedVariable& namedVar) const
{
        const auto& joinPath = namedVar.RareFields.get().OwnFlagMayBeFalseControlPath;
        return ownFlagControlPath_.size() <= joinPath.size()
            && std::equal(ownFlagControlPath_.begin(), ownFlagControlPath_.end(), joinPath.begin());
}

// The escape count of a block a slot holds as a borrow: far from zero, so no holder's release frees it.
static constexpr int32_t kBorrowedEscapeCount = INT32_MIN / 2;

void LLVMBackend::SetVariableOwning(const std::string& varName, bool value)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).IsOwning = value;
                if ((*it).TypeAndValue.IsArrayView && (*it).Storage != nullptr
                    && llvm::isa<llvm::AllocaInst>((*it).Storage)
                    && (*it).FieldName.empty())
                {
                    if (value) ownFlagDefinitelyReowned_.insert((*it).Storage);
                    else ownFlagDefinitelyReowned_.erase((*it).Storage);
                }
                if ((*it).OwnFlagMayBeFalse
                    && IsOutsideOwnFlagControlPath((*it)))
                {
                    (*it).OwnFlagMayBeFalse = false;
                    if ((*it).RareFields.engaged()) (*it).RareFields.mut().OwnFlagMayBeFalseControlPath.clear();
                }
                // Keep an active ownership flag in step at the program point of the ownership event.
                auto* flag = (*it).OwnFlag;
                if ((*it).OwnFlagActive && flag != nullptr && IsInsertBlockLive()
                    && flag->getFunction() == builder->GetInsertBlock()->getParent())
                {
                    if (value) MarkSlotOwned((*it));
                    else builder->CreateStore(builder->getInt1(false), flag);
                }
                return;
            }
        }
    }

void LLVMBackend::SetVariableBorrowedFieldProvenance(const std::string& varName,
                                                     const NamedVariable& source)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it == nullptr) continue;
            (*it).OwningStructName = source.OwningStructName;
            (*it).FieldName = source.FieldName;
            (*it).IsBorrowed = source.IsBorrowed;
            (*it).BorrowedOrigin = source.BorrowedOrigin;
            return;
        }
}

void LLVMBackend::SetVariableJoinFieldProvenance(const std::string& varName,
                                                 uint32_t joinFieldBorrow)
{
        const ViewFieldBorrow* borrow = FindViewFieldBorrow(joinFieldBorrow);
        if (borrow == nullptr) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it == nullptr) continue;
            (*it).OwningStructName = borrow->Struct;
            (*it).FieldName = borrow->Field;
            (*it).IsBorrowed = true;
            (*it).BorrowedOrigin = borrow->Origin;
            return;
        }
}

void LLVMBackend::SetVariableOwnFlagValue(const std::string& varName, bool mayOwn,
                                         llvm::Value* value, bool runtimeCanBeFalse,
                                         bool updateRuntimeFlag)
{
        if (varName.empty() || value == nullptr || !value->getType()->isIntegerTy(1)) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it == nullptr) continue;
            auto& namedVar = (*it);
            namedVar.IsOwning = mayOwn;
            if (namedVar.TypeAndValue.IsArrayView && namedVar.Storage != nullptr
                && llvm::isa<llvm::AllocaInst>(namedVar.Storage) && namedVar.FieldName.empty())
            {
                if (mayOwn && !runtimeCanBeFalse)
                    ownFlagDefinitelyReowned_.insert(namedVar.Storage);
                else ownFlagDefinitelyReowned_.erase(namedVar.Storage);
            }
            if (runtimeCanBeFalse)
            {
                namedVar.OwnFlagMayBeFalse = true;
                if (!ownFlagControlPath_.empty() || namedVar.RareFields.engaged())
                    namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath = ownFlagControlPath_;
            }
            else if (!namedVar.OwnFlagMayBeFalse
                || IsOutsideOwnFlagControlPath(namedVar))
            {
                namedVar.OwnFlagMayBeFalse = false;
                if (namedVar.RareFields.engaged()) namedVar.RareFields.mut().OwnFlagMayBeFalseControlPath.clear();
            }
            if (!updateRuntimeFlag || namedVar.OwnFlag == nullptr) return;
            if (namedVar.RarePtrs.get().OwnFlagInit != nullptr)
            {
                namedVar.RarePtrs.get().OwnFlagInit->setOperand(0, builder->getInt1(false));
                if (namedVar.RarePtrs.engaged()) namedVar.RarePtrs.mut().OwnFlagInit = nullptr;
            }
            if (IsInsertBlockLive()
                && namedVar.OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            {
                namedVar.OwnFlagActive = true;
                StoreSlotOwnFlag(namedVar, value);
            }
            return;
        }
    }

void LLVMBackend::SetArrayViewOwnFlagFromRawArrayResult(const std::string& varName,
                                                        llvm::Value* value)
{
        const auto* raw = FindRawArrayResult(value);
        if (raw == nullptr) return;
        llvm::Value* runtimeOwns = raw->RuntimeOwns;
        bool runtimeCanBeFalse = !raw->Owns;
        if (runtimeOwns == nullptr)
            runtimeOwns = builder->getInt1(raw->Owns);
        else if (const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(runtimeOwns))
            runtimeCanBeFalse = constant->isZero();
        const bool updateRuntimeFlag = raw->RuntimeOwns != nullptr || !raw->Owns;
        SetVariableOwnFlagValue(varName, RawArrayResultMayOwn(value), runtimeOwns,
                                runtimeCanBeFalse, updateRuntimeFlag);
    }

void LLVMBackend::ActivateOwnFlag(const std::string& varName)
{
        if (varName.empty() || stackNamedVariable.empty()) return;
        auto& frame = stackNamedVariable.back().namedVariable;
        auto it = frame.find(varName);
        if (it == frame.end() || it->second.RarePtrs.get().OwnFlagInit == nullptr) return;
        it->second.RarePtrs.get().OwnFlagInit->setOperand(0, builder->getInt1(it->second.IsOwning));
        if (it->second.RarePtrs.engaged()) it->second.RarePtrs.mut().OwnFlagInit = nullptr;
        it->second.OwnFlagActive = true;
        // `T* b = move a;` adopted a's block: the adoption answers to a's aliases too.
        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(it->second.Storage);
        if (!it->second.IsOwning || slot == nullptr || !IsInsertBlockLive()) return;
        llvm::StoreInst* last = nullptr;
        for (llvm::User* u : slot->users())
            if (auto* st = llvm::dyn_cast<llvm::StoreInst>(u))
                if (st->getPointerOperand() == slot && st->getParent() == builder->GetInsertBlock()
                    && (last == nullptr || last->comesBefore(st)))
                    last = st;
        if (last != nullptr) GateOwnFlagAdoption(it->second, last->getValueOperand());
    }

void LLVMBackend::GateOwnFlagAdoption(const NamedVariable& nv, llvm::Value* stored)
{
        if (!nv.OwnFlagActive || nv.OwnFlag == nullptr || stored == nullptr || !IsInsertBlockLive()
            || nv.OwnFlag->getFunction() != builder->GetInsertBlock()->getParent()) return;
        auto* dest = llvm::dyn_cast_or_null<llvm::AllocaInst>(nv.Storage);
        auto* ld = llvm::dyn_cast<llvm::LoadInst>(stored->stripPointerCasts());
        if (dest == nullptr || ld == nullptr || !ld->getType()->isPointerTy()) return;
        auto* src = llvm::dyn_cast<llvm::AllocaInst>(ld->getPointerOperand());
        if (src == nullptr || src == dest || src->getFunction() != dest->getFunction()) return;
        // Stored false at entry (adopter does not own: leak, never free) until the post-walk
        // scan proves no alias of the source slot reaches the transferring load.
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                       nv.TypeAndValue.VariableName + ".adopt");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        NoteOwnSlotLeavingLoad(ld);
        ownAdoptGates_.push_back({ src, dest, init, ld });
        StoreSlotOwnFlag(nv, builder->CreateLoad(builder->getInt1Ty(), gateSlot, "own.adopt"));
    }

const LLVMBackend::NamedVariable* LLVMBackend::FindMovedIfaceOwner(const llvm::Value* fatValue,
                                                                    std::string* nameOut) const
{
        // A move expression's copy has no slot: its fat value is the load of the moved local's slot.
        const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(fatValue);
        if (load == nullptr) return nullptr;
        if (nameOut != nullptr) *nameOut = FindVariableNameByStorage(load->getPointerOperand());
        return FindVariableByStorage(load->getPointerOperand());
    }

LLVMBackend::NamedVariable* LLVMBackend::FindStackVariableByStorage(const llvm::Value* storage)
{
        if (storage == nullptr) return nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
            for (auto& [name, nv] : frame.namedVariable)
                if (nv.Storage == storage) return &nv;
        return nullptr;
    }

LLVMBackend::NamedVariable* LLVMBackend::FindStackArgumentByStorage(const llvm::Value* storage)
{
        if (storage == nullptr) return nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
            for (auto& [name, nv] : frame.functionArgument)
                if (nv.Storage == storage) return &nv;
        return nullptr;
    }

bool LLVMBackend::IsOwnedAtScopeExit(const NamedVariable& nv) const
{
        if (nv.IsOwning) return true;
        return nv.BorrowSuppressedOwner && nv.OwnFlagActive && nv.OwnFlag != nullptr;
    }

void LLVMBackend::MarkNonLocalViewFieldMoved(const llvm::Value* rootStorage,
                                              const std::string& fieldPath)
{
        if (rootStorage == nullptr || fieldPath.empty()) return;
        for (auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.RootStorage != rootStorage || state.FieldMovePath != fieldPath
                || state.OwnFlag == nullptr || !IsInsertBlockLive()
                || state.Function != builder->GetInsertBlock()->getParent()) continue;
            builder->CreateStore(builder->getInt1(false), state.OwnFlag);
            if (state.RawArrayLengthStorage != nullptr)
                builder->CreateStore(builder->getInt64(-1), state.RawArrayLengthStorage);
        }
}

void LLVMBackend::DropNonLocalViewFields(const NamedVariable& root)
{
        if (root.Storage == nullptr || builder == nullptr || !IsInsertBlockLive()) return;
        auto* function = builder->GetInsertBlock()->getParent();
        for (auto it = nonLocalViewOwnershipStates_.rbegin();
             it != nonLocalViewOwnershipStates_.rend(); ++it)
        {
            if (it->RootStorage != root.Storage || it->Function != function
                || it->OwnFlag == nullptr || it->BaseType == nullptr
                || !it->BaseType->isPointerTy()) continue;
            auto* fieldStorage = RecomputeNonLocalViewFieldStorage(*it);
            if (fieldStorage == nullptr) continue;
            NamedVariable field;
            field.Storage = fieldStorage;
            field.BaseType = it->BaseType;
            field.TypeAndValue = it->FieldType;
            field.TypeAndValue.Pointer = true;
            field.IsOwning = true;
            field.OwnFlag = it->OwnFlag;
            field.OwnFlagActive = true;
            field.RawArrayLengthStorage = it->RawArrayLengthStorage;
            field.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::RefCountStorage, it->RefCountStorage);
            field.AllocAlignment = it->AllocAlignment;
            if (field.RarePtrs.get().RefCountStorage == nullptr)
                // The aggregate's field owns its backing block, not the view's element lifetime.
                EmitOwningPtrCleanup(field, nullptr, nullptr,
                    !CxxClassUsesCxxAllocator(field.TypeAndValue.TypeName));
            else
            {
                auto* releaseBlock = llvm::BasicBlock::Create(
                    *context, "view.ref.release", function);
                auto* afterBlock = llvm::BasicBlock::Create(
                    *context, "view.ref.after", function);
                auto* owns = builder->CreateLoad(builder->getInt1Ty(), field.OwnFlag);
                builder->CreateCondBr(owns, releaseBlock, afterBlock);
                builder->SetInsertPoint(releaseBlock);
                auto* current = builder->CreateLoad(builder->getInt32Ty(), field.RarePtrs.get().RefCountStorage);
                auto* remaining = builder->CreateSub(current, builder->getInt32(1), "view.refdec");
                builder->CreateStore(remaining, field.RarePtrs.get().RefCountStorage);
                EmitConditionalOwningPtrCleanup(field, remaining);
                builder->CreateBr(afterBlock);
                builder->SetInsertPoint(afterBlock);
            }
            builder->CreateStore(llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(field.BaseType)), field.Storage);
            builder->CreateStore(builder->getInt1(false), field.OwnFlag);
            builder->CreateStore(builder->getInt64(-1), field.RawArrayLengthStorage);
        }
}

void LLVMBackend::ActivateParamOwnFlag(NamedVariable& nv)
{
        // The init store sits right after the flag's alloca in the entry block, so it runs before any
        // path that reaches the borrowing store; a move parameter owns its pointee from entry.
        if (nv.OwnFlagActive || nv.OwnFlag != nullptr || !nv.IsOwning
            || !llvm::isa_and_nonnull<llvm::AllocaInst>(nv.Storage)) return;
        nv.OwnFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                   nv.TypeAndValue.VariableName + ".owns");
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(nv.OwnFlag->getParent(), std::next(nv.OwnFlag->getIterator()));
            builder->CreateStore(builder->getInt1(true), nv.OwnFlag);
        }
        nv.OwnFlagActive = true;
    }

void LLVMBackend::RearmParamOwner(const std::string& name)
{
        // SetVariableOwning searches locals alone, so an owning store into a move parameter re-arms
        // it here: the compile-time owner bit (when a borrow cleared it) and the runtime flag.
        if (name.empty()) return;
        NamedVariable* nv = nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (frame.FindVisibleLocal(name) != nullptr) return;
            if (auto* it = frame.FindVisibleArgument(name))
            {
                nv = &(*it);
                break;
            }
        }
        if (nv == nullptr || !nv->OwnFlagActive || nv->OwnFlag == nullptr) return;
        // Re-owned: the suppression is spent (a stale flag let the return path free the returned value).
        if (nv->BorrowSuppressedOwner) { nv->IsOwning = true; nv->BorrowSuppressedOwner = false; }
        if (IsInsertBlockLive() && nv->OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            MarkSlotOwned(*nv);
    }

LLVMBackend::NamedVariable* LLVMBackend::FindAdoptingPointerParam(const llvm::Value* storage)
{
        auto* nv = FindStackArgumentByStorage(storage);
        if (nv == nullptr || FindStackVariableByStorage(storage) != nullptr) return nullptr;
        const auto& tv = nv->TypeAndValue;
        if (!tv.Pointer || tv.IsMove || tv.IsUnique || tv.IsArrayView || tv.IsInterface
            || tv.IsInterfacePointer || tv.IsFunctionPointer || tv.IsAlias || tv.ElemPointer || tv.TypeName == "void"
            || (nv->IsOwning && !nv->AdoptedParamOwner) || nv->IsOwningStruct || nv->IsOwningString
            || !llvm::isa<llvm::AllocaInst>(nv->Storage))
            return nullptr;
        return nv;
    }

void LLVMBackend::EnsureAdoptingParamOwnFlag(NamedVariable& nv, bool ownedStore)
{
        if (nv.OwnFlag != nullptr || !IsInsertBlockLive()) return;
        // A loop store may run after an adopting store parsed later in the body, so it needs the
        // flag now to release that block; outside loops only an owned store creates it.
        auto* fn = builder->GetInsertBlock()->getParent();
        const bool inLoop = !ownFlagLoopReownSnapshots_.empty()
            && ownFlagLoopReownSnapshots_.back().function == fn;
        if (!ownedStore && !inLoop) return;
        // False at entry: paths that never reach an adopting store keep the caller's borrow.
        nv.OwnFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                   nv.TypeAndValue.VariableName + ".owns");
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(nv.OwnFlag->getParent(), std::next(nv.OwnFlag->getIterator()));
            builder->CreateStore(builder->getInt1(false), nv.OwnFlag);
        }
        nv.OwnFlagActive = true;
    }

void LLVMBackend::AdoptOwnedStoreIntoParam(NamedVariable& nv)
{
        EnsureAdoptingParamOwnFlag(nv, true);
        if (nv.OwnFlag == nullptr) return;
        nv.IsOwning = true;
        nv.AdoptedParamOwner = true;
        nv.BorrowSuppressedOwner = false;
        nv.IsBorrowed = false;
        nv.BorrowedOrigin.clear();
        if (IsInsertBlockLive() && nv.OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            MarkSlotOwned(nv);
    }

void LLVMBackend::ReleaseParamAdoptionForCapture(const std::string& name)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (frame.FindVisibleLocal(name) != nullptr) return;
            auto* it = frame.FindVisibleArgument(name);
            if (it == nullptr) continue;
            auto& nv = (*it);
            if (!nv.AdoptedParamOwner) return;
            // A by-value lambda capture cannot carry the adoption into the env (closure captures of an
            // owning raw local are not transferred either), so the parameter reverts to its borrow.
            nv.AdoptedParamOwner = false;
            nv.IsOwning = false;
            nv.IsBorrowed = true;
            nv.BorrowedOrigin = name;
            if (nv.OwnFlag != nullptr && IsInsertBlockLive()
                && nv.OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
                builder->CreateStore(builder->getInt1(false), nv.OwnFlag);
            return;
        }
    }

void LLVMBackend::ArmSuppressedOwnFlag(const std::string& name)
{
        if (name.empty() || stackNamedVariable.empty()) return;
        NamedVariable* nv = nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                nv = &(*it);
            else if (auto* it2 = frame.FindVisibleArgument(name))
                nv = &(*it2);
            if (nv != nullptr) break;
        }
        if (nv == nullptr || !nv->BorrowSuppressedOwner || !nv->OwnFlagActive || nv->OwnFlag == nullptr
            || !IsInsertBlockLive()
            || nv->OwnFlag->getFunction() != builder->GetInsertBlock()->getParent()) return;
        MarkSlotOwned(*nv);
    }

bool LLVMBackend::OwnRestOfBlockAfterCrossBlockStore(llvm::Value* storage, size_t frameIndex)
{
        if (storage == nullptr || frameIndex >= stackNamedVariable.size()) return false;
        NamedVariable* nv = nullptr;
        for (size_t i = frameIndex + 1; i-- > 0 && nv == nullptr;)
            for (auto& [name, local] : stackNamedVariable[i].namedVariable)
                if (local.Storage == storage) { nv = &local; break; }
        if (nv == nullptr || !llvm::isa<llvm::AllocaInst>(storage)) return false;
        stackNamedVariable[frameIndex].scopedOwnedRebinds.push_back({ storage, *nv });
        nv->IsBorrowed = false;
        nv->BorrowedOrigin.clear();
        if (nv->RareFields.engaged()) nv->RareFields.mut().BorrowedUniqueField.clear();
        nv->BorrowedUniqueFieldViaCall = false;
        nv->BorrowedThroughField = false;
        nv->BorrowsOwningLocal = false;
        if (nv->RareFields.engaged()) nv->RareFields.mut().OwningLocalOrigin.clear();
        if (nv->RarePtrs.engaged()) nv->RarePtrs.mut().OwningLocalStorage = nullptr;
        nv->OwningLocalBorrowAfterRebind = false;
        if (nv->RarePtrs.engaged()) nv->RarePtrs.mut().AssignBorrowBlock = nullptr;
        nv->IsOwning = true;
        nv->BorrowSuppressedOwner = false;
        return true;
    }

void LLVMBackend::RestoreScopedOwnedRebinds(StackState& frame)
{
        // Newest first, so the first store's snapshot (the state on entry to the block) wins.
        for (auto it = frame.scopedOwnedRebinds.rbegin(); it != frame.scopedOwnedRebinds.rend(); ++it)
        {
            NamedVariable* nv = nullptr;
            for (auto& f : std::ranges::reverse_view(stackNamedVariable))
            {
                for (auto& [name, local] : f.namedVariable)
                    if (local.Storage == it->Storage) { nv = &local; break; }
                if (nv != nullptr) break;
            }
            if (nv == nullptr) continue;
            const NamedVariable& saved = it->Saved;
            nv->IsBorrowed = saved.IsBorrowed;
            nv->BorrowedOrigin = saved.BorrowedOrigin;
            if (saved.RareFields.engaged() || nv->RareFields.engaged())
                nv->RareFields.mut().BorrowedUniqueField = saved.RareFields.get().BorrowedUniqueField;
            nv->BorrowedUniqueFieldViaCall = saved.BorrowedUniqueFieldViaCall;
            nv->BorrowedThroughField = saved.BorrowedThroughField;
            nv->BorrowsOwningLocal = saved.BorrowsOwningLocal;
            if (saved.RareFields.engaged() || nv->RareFields.engaged())
                nv->RareFields.mut().OwningLocalOrigin = saved.RareFields.get().OwningLocalOrigin;
            if (saved.RarePtrs.engaged() || nv->RarePtrs.engaged()) nv->RarePtrs.mut().OwningLocalStorage = saved.RarePtrs.get().OwningLocalStorage;
            nv->OwningLocalBorrowAfterRebind = saved.OwningLocalBorrowAfterRebind;
            if (saved.RarePtrs.engaged() || nv->RarePtrs.engaged()) nv->RarePtrs.mut().AssignBorrowBlock = saved.RarePtrs.get().AssignBorrowBlock;
            nv->IsOwning = saved.IsOwning;
            nv->BorrowSuppressedOwner = saved.BorrowSuppressedOwner;
        }
        frame.scopedOwnedRebinds.clear();
    }

// The slot now holds a new block, owned when `owns`: an owned block has one holder, so its field-escape
// count starts again at one; a borrowed one parks the count so no holder's release frees it.
void LLVMBackend::StoreSlotOwnFlag(const NamedVariable& nv, llvm::Value* owns)
{
        builder->CreateStore(owns, nv.OwnFlag);
        if (auto* count = nv.RarePtrs.get().RefCountStorage; count != nullptr)
            builder->CreateStore(builder->CreateSelect(owns, builder->getInt32(1),
                                                       builder->getInt32(kBorrowedEscapeCount)), count);
    }

void LLVMBackend::MarkSlotOwned(const NamedVariable& nv) { StoreSlotOwnFlag(nv, builder->getInt1(true)); }

void LLVMBackend::EmitOwnedPtrRelease(const NamedVariable& namedVar, llvm::Value* replacement,
                                      llvm::Value* rhsOwnerSlot, bool rhsBorrowedParam)
{
        if (!namedVar.OwnFlagActive || namedVar.OwnFlag == nullptr || replacement == nullptr
            || !replacement->getType()->isPointerTy() || !IsInsertBlockLive()
            || namedVar.OwnFlag->getFunction() != builder->GetInsertBlock()->getParent()) return;
        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(namedVar.Storage);
        if (slot == nullptr) return;
        // An opaque / void pointee was never allocated by `new`, so the local can never own it.
        if (!namedVar.TypeAndValue.ElemPointer)
        {
            TypeAndValue pointee{ .TypeName = namedVar.TypeAndValue.TypeName };
            llvm::Type* t = namedVar.TypeAndValue.TypeName.empty() ? nullptr : GetType(pointee);
            if (t == nullptr || !t->isSized()) return;
        }
        llvm::Value* gate = builder->getInt1(true);
        llvm::StoreInst* releaseGateInit = nullptr;
        {
            // Stored false until the post-walk scan proves this slot has no live alias.
            auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                           namedVar.TypeAndValue.VariableName + ".release");
            {
                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
                releaseGateInit = builder->CreateStore(builder->getInt1(false), gateSlot);
            }
            gate = builder->CreateLoad(builder->getInt1Ty(), gateSlot, "own.gate");
        }
        // The runtime own bit avoids releasing borrowed values; the alias gate also protects
        // owners whose block was copied out of this slot before the reassignment.
        auto* old = builder->CreateLoad(namedVar.BaseType, namedVar.Storage, "own.old");
        ownReleaseGates_.push_back({ slot, releaseGateInit, old });
        auto* same = builder->CreateICmpEQ(old, replacement, "own.same");
        auto* owned = builder->CreateLoad(builder->getInt1Ty(), namedVar.OwnFlag, "own.owned");
        // A field escape already cleared the flag (ClearOwnFlag), so an escaped block is never
        // released here; the replacement block starts a fresh field-escape count of one holder.
        auto* preBlock = builder->GetInsertBlock();
        std::unordered_set<llvm::User*> priorReads(slot->user_begin(), slot->user_end());
        EmitOwningPtrCleanup(namedVar, replacement, gate);
        // The release's own reads of the OLD value (compares, its destructor and delete under the
        // own bit) are not aliases of it: IsAddressOnlyPointerSlot skips them.
        old->setMetadata("cflat.own-release-read", llvm::MDNode::get(*context, {}));
        for (llvm::User* user : slot->users())
            if (auto* read = llvm::dyn_cast<llvm::LoadInst>(user); read != nullptr && !priorReads.contains(user))
                read->setMetadata("cflat.own-release-read", llvm::MDNode::get(*context, {}));
        RetargetStraightLineBlockFacts(preBlock, builder->GetInsertBlock());
        // The flag guards the block the slot holds NOW. A fresh or moved block sets it after this; any other
        // replacement is a borrow, so an old block that stayed aliased leaks instead of passing its flag on.
        const bool rhsNotHeap = llvm::isa<llvm::ConstantPointerNull>(replacement)
            || IsProvableNonHeapAddress(replacement) || rhsBorrowedParam;
        llvm::Value* next = builder->getInt1(false);
        // A borrow of an owning local: disown while that owner still holds (and owns) the block;
        // otherwise the round-1 rule (never adopt a block that may be moved or still aliased).
        const NamedVariable* owner = rhsOwnerSlot != nullptr && !rhsNotHeap
            ? FindStackVariableByStorage(rhsOwnerSlot) : nullptr;
        if (owner != nullptr && owner->Storage != namedVar.Storage && owner->BaseType != nullptr
            && owner->BaseType->isPointerTy()
            && llvm::isa<llvm::AllocaInst>(owner->Storage)
            && llvm::cast<llvm::AllocaInst>(owner->Storage)->getFunction()
                == builder->GetInsertBlock()->getParent())
        {
            auto* held = builder->CreateICmpEQ(
                builder->CreateLoad(owner->BaseType, owner->Storage, "own.src"), replacement);
            if (owner->OwnFlagActive && owner->OwnFlag != nullptr)
                held = builder->CreateAnd(
                    held, builder->CreateLoad(builder->getInt1Ty(), owner->OwnFlag, "own.srcowns"));
            else if (!owner->IsOwning)
                held = builder->getInt1(false);
            next = builder->CreateSelect(held, builder->getInt1(false), next);
        }
        llvm::Value* finalFlag = builder->CreateSelect(same, owned, next);
        auto* fn = builder->GetInsertBlock()->getParent();
        auto frameOf = [&](const llvm::Value* storage) -> size_t {
            for (size_t i = stackNamedVariable.size(); i-- > 0;)
            {
                for (const auto& [n, nv] : stackNamedVariable[i].namedVariable)
                    if (nv.Storage == storage) return i;
                for (const auto& [n, nv] : stackNamedVariable[i].functionArgument)
                    if (nv.Storage == storage) return i;
            }
            return SIZE_MAX;
        };
        auto* nullPtr = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(old->getType()));
        // Adopt the block a withheld release of the borrow's owner abandoned, when this store
        // hands over exactly that block (the owner holds something else now, so nobody owns it).
        auto* ownerSlot = rhsNotHeap ? nullptr : llvm::dyn_cast_or_null<llvm::AllocaInst>(rhsOwnerSlot);
        auto* borrowLoad = llvm::dyn_cast<llvm::LoadInst>(replacement->stripPointerCasts());
        auto orphanIt = ownerSlot == nullptr ? ownOrphanSlots_.end() : ownOrphanSlots_.find(ownerSlot);
        const size_t destFrame = frameOf(slot);
        const size_t ownerFrame = ownerSlot == nullptr ? SIZE_MAX : frameOf(ownerSlot);
        if (orphanIt != ownOrphanSlots_.end() && orphanIt->second->getFunction() == fn
            && borrowLoad != nullptr && llvm::isa<llvm::AllocaInst>(borrowLoad->getPointerOperand())
            && borrowLoad->getPointerOperand() != ownerSlot && borrowLoad->getPointerOperand() != slot
            && destFrame != SIZE_MAX && ownerFrame != SIZE_MAX && destFrame <= ownerFrame)
        {
            auto* orphanSlot = orphanIt->second;
            auto* adoptGate = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                            namedVar.TypeAndValue.VariableName + ".orphan.adopt");
            llvm::StoreInst* init = nullptr;
            {
                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                builder->SetInsertPoint(adoptGate->getParent(), std::next(adoptGate->getIterator()));
                init = builder->CreateStore(builder->getInt1(false), adoptGate);
            }
            OwnOrphanAdoptGate record{ ownerSlot, slot, init, borrowLoad, {} };
            for (size_t i = 0; i < destFrame; ++i)
            {
                for (const auto& [n, nv] : stackNamedVariable[i].namedVariable)
                    if (nv.Storage != nullptr) record.OuterSlots.insert(nv.Storage);
                for (const auto& [n, nv] : stackNamedVariable[i].functionArgument)
                    if (nv.Storage != nullptr) record.OuterSlots.insert(nv.Storage);
            }
            ownOrphanAdoptGates_.push_back(std::move(record));
            auto* orphan = builder->CreateLoad(old->getType(), orphanSlot, "own.orphan");
            auto* adopt = builder->CreateAnd(
                builder->CreateLoad(builder->getInt1Ty(), adoptGate, "own.orphan.gate"),
                builder->CreateAnd(builder->CreateICmpEQ(replacement, orphan),
                                   builder->CreateICmpNE(orphan, nullPtr)), "own.orphan.take");
            builder->CreateStore(builder->CreateSelect(adopt, nullPtr, orphan), orphanSlot);
            finalFlag = builder->CreateSelect(adopt, builder->getInt1(true), finalFlag);
        }
        builder->CreateStore(finalFlag, namedVar.OwnFlag);
        // Record what this store abandons when a withheld release keeps an owned block alive for
        // a local borrow of this slot, so a later store of that block through the borrow adopts it.
        const bool borrowedLocally = std::ranges::any_of(stackNamedVariable, [&](const auto& frame) {
            return std::ranges::any_of(frame.namedVariable, [&](const auto& entry) {
                return entry.second.BorrowsOwningLocal && entry.second.RarePtrs.get().OwningLocalStorage == slot; }); });
        if (borrowedLocally && releaseGateInit != nullptr)
        {
            auto& orphanSlot = ownOrphanSlots_[slot];
            if (orphanSlot == nullptr || orphanSlot->getFunction() != fn)
            {
                orphanSlot = AllocaAtEntry(old->getType(), nullptr,
                                           namedVar.TypeAndValue.VariableName + ".orphan");
                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                builder->SetInsertPoint(orphanSlot->getParent(), std::next(orphanSlot->getIterator()));
                builder->CreateStore(nullPtr, orphanSlot);
            }
            auto* abandon = builder->CreateAnd(builder->CreateAnd(owned, builder->CreateNot(gate)),
                builder->CreateAnd(builder->CreateNot(same), builder->CreateICmpNE(old, nullPtr)),
                "own.abandon");
            // A fresh load, noted as leaving, so recording the block is no alias of the slot.
            auto* abandoned = builder->CreateLoad(old->getType(), slot, "own.abandoned");
            NoteOwnSlotLeavingLoad(abandoned);
            auto* current = builder->CreateLoad(old->getType(), orphanSlot, "own.orphan.cur");
            builder->CreateStore(builder->CreateSelect(abandon, abandoned, current), orphanSlot);
        }
        if (namedVar.RarePtrs.get().RefCountStorage != nullptr)
        {
            auto* count = builder->CreateLoad(builder->getInt32Ty(), namedVar.RarePtrs.get().RefCountStorage);
            // A borrowed replacement never counts down to its own release; MarkSlotOwned restarts it.
            builder->CreateStore(builder->CreateSelect(same, count, builder->getInt32(kBorrowedEscapeCount)),
                                 namedVar.RarePtrs.get().RefCountStorage);
        }
    }

// Drops the element-borrow fact once no block still holds a Borrow event.
static void ClearOwnedElementFactWithoutBorrow(LLVMBackend::NamedVariable& nv)
{
        if (std::ranges::any_of(nv.OwnedElementEvents, [](const auto& e) { return e.Borrow; })) return;
        nv.OwnedElementEvents.clear();
        nv.BorrowsOwnedElement = false;
        if (nv.RareFields.engaged()) nv.RareFields.mut().OwnedElementContainer.clear();
        nv.BorrowedElementExternallyOwned = false;
}

void LLVMBackend::RetargetStraightLineBlockFacts(llvm::BasicBlock* from, llvm::BasicBlock* to)
{
        if (from == nullptr || to == nullptr || from == to) return;
        auto retarget = [&](NamedVariable& nv)
        {
            if (nv.DeclarationBlock == from) nv.DeclarationBlock = to;
            // An unallocated group holds only nulls, and `from` is not null.
            if (nv.RarePtrs.engaged())
            {
                auto& rare = nv.RarePtrs.mut();
                for (llvm::BasicBlock** b : { &rare.OwnedStringBorrowBlock, &rare.ReboundBlock,
                                              &rare.ExplicitNullBlock, &rare.BondDeclBlock, &rare.AssignBorrowBlock })
                    if (*b == from) *b = to;
            }
            // The invoke's block events move to its normal destination; an event already there is newer.
            auto& events = nv.OwnedElementEvents;
            for (auto& e : events)
                if (e.Block == from && std::ranges::none_of(events, [&](const auto& o) { return o.Block == to; }))
                    e.Block = to;
        std::erase_if(events.mut(), [&](const auto& e) { return e.Block == from; });
            ClearOwnedElementFactWithoutBorrow(nv);
        };
        for (auto& frame : stackNamedVariable)
        {
            for (auto& [name, nv] : frame.namedVariable) retarget(nv);
            for (auto& [name, nv] : frame.functionArgument) retarget(nv);
        }
    }

void LLVMBackend::NoteOwnSlotLeavingLoad(const llvm::Value* load)
{
        if (llvm::isa_and_nonnull<llvm::LoadInst>(load))
            ownSlotLeavingLoads_.emplace_back(const_cast<llvm::Value*>(load));
    }

/*
 * Where may a copy of the block an owning slot holds live on elsewhere? A load of the slot whose
 * value (or a pointer derived from it, or a pointer read out of its pointee) is stored anywhere
 * but back into the slot, handed to a callee that may retain it, or used in an unmodelled way
 * escapes at that load; any use of the slot other than a load or a store into it (`&p`) escapes
 * at that use. Loads that free or null the slot (ownSlotLeavingLoads_) alias nothing.
 */
std::vector<const llvm::Instruction*> LLVMBackend::OwnedSlotAliasPoints(
    const llvm::AllocaInst* slot, const std::unordered_set<const llvm::Value*>& leavingLoads)
{
        std::vector<const llvm::Instruction*> points;
        for (const llvm::User* u : slot->users())
        {
            const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
            if (inst == nullptr) { points.push_back(slot); continue; }
            if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
            {
                if (st->getPointerOperand() != slot || st->getValueOperand() == slot)
                    points.push_back(inst);
                continue;
            }
            const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst);
            if (ld == nullptr) { points.push_back(inst); continue; }
            if (!leavingLoads.contains(ld) && OwnedSlotLoadEscapes(ld, slot))
                points.push_back(ld);
        }
        return points;
    }

// `t = t->next`: v reads a raw field out of the block that `root` (a load of the slot) points at. The
// store site marks the read only when releasing that block cannot free what the field points at.
static bool FieldReadOfBlock(const llvm::Value* v, const llvm::LoadInst* root)
{
        auto* read = llvm::dyn_cast<llvm::LoadInst>(v);
        auto* field = read != nullptr ? llvm::dyn_cast<llvm::GetElementPtrInst>(read->getPointerOperand()) : nullptr;
        return field != nullptr && field->getPointerOperand() == root
            && read->getMetadata("cflat.own-walk") != nullptr;
}

bool LLVMBackend::OwnedSlotLoadEscapes(const llvm::LoadInst* root, const llvm::AllocaInst* slot)
{
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        visited.insert(root);
        work.push_back(root);
        while (!work.empty())
        {
            if (visited.size() > kMaxRetainUses) return true;
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) return true;
                // A comparison yields a bool; a return ends the frame before any later rebind.
                if (llvm::isa<llvm::ICmpInst>(inst) || llvm::isa<llvm::ReturnInst>(inst)) continue;
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (st->getValueOperand() != v) continue;       // writing THROUGH the block
                    // `p = p` stores the slot's own value back; any other destination aliases.
                    if (st->getPointerOperand() == slot && (v == root || FieldReadOfBlock(v, root))) continue;
                    return true;
                }
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    // A scalar read ends here; a pointer read out of the block may die with it.
                    if (TypeHoldsPointer(ld->getType()) && visited.insert(ld).second)
                        work.push_back(ld);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr) return true;
                    if (CallIsPointerOpaqueIntrinsic(callee))
                    {
                        if (callee->getName().starts_with("llvm.mem")) return true;
                        continue;
                    }
                    // An element / field destroyed and written back over (`s[0] = x`).
                    if (CallIsOverwrittenFieldDestructor(call, v)) continue;
                    bool passedAsArg = false;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                    {
                        if (call->getArgOperand(i) != v) continue;
                        passedAsArg = true;
                        if (ParameterRetainsArgument(callee, i, 0)) return true;
                    }
                    if (!passedAsArg) return true;
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst) || llvm::isa<llvm::InsertValueInst>(inst)
                    || llvm::isa<llvm::ExtractValueInst>(inst))
                {
                    if (visited.insert(inst).second) work.push_back(inst);
                    continue;
                }
                return true;
            }
        }
        return false;
    }

/*
 * Every local slot a copy of `owner`'s blocks was stored into, transitively. True only when each
 * copy is a plain local that is read, compared, or copied on to another local: never freed, moved,
 * passed to a call, stored elsewhere or written back into the owner. The adopting load is exempt.
 */
bool LLVMBackend::CollectOrphanCopySlots(const llvm::AllocaInst* owner, const llvm::LoadInst* site,
                                         const std::unordered_set<const llvm::Value*>& leavingLoads,
                                         std::unordered_set<const llvm::AllocaInst*>& copies)
{
        std::vector<const llvm::AllocaInst*> work;
        auto staysLocal = [&](const llvm::LoadInst* root) {
            llvm::SmallVector<const llvm::Value*, 8> stack{ root };
            llvm::SmallPtrSet<const llvm::Value*, 8> visited{ root };
            while (!stack.empty())
            {
                const llvm::Value* v = stack.pop_back_val();
                for (const llvm::User* u : v->users())
                {
                    const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                    if (inst == nullptr) return false;
                    if (llvm::isa<llvm::ICmpInst>(inst) || llvm::isa<llvm::LoadInst>(inst)) continue;
                    if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                    {
                        if (st->getPointerOperand() == v && st->getValueOperand() != v) continue;
                        auto* dst = llvm::dyn_cast<llvm::AllocaInst>(st->getPointerOperand());
                        if (v != root || dst == nullptr || dst == owner) return false;
                        if (copies.insert(dst).second) work.push_back(dst);
                        continue;
                    }
                    if (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst);
                        gep != nullptr && gep->getPointerOperand() == v)
                    {
                        if (visited.insert(gep).second) stack.push_back(gep);
                        continue;
                    }
                    return false;
                }
            }
            return true;
        };
        for (const llvm::User* u : owner->users())
        {
            const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
            if (inst == nullptr) return false;
            if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
            {
                if (st->getPointerOperand() != owner || st->getValueOperand() == owner) return false;
                continue;
            }
            const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst);
            if (ld == nullptr) return false;
            if (!leavingLoads.contains(ld) && !staysLocal(ld)) return false;
        }
        while (!work.empty())
        {
            const auto* copy = work.back();
            work.pop_back();
            for (const llvm::User* u : copy->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) return false;
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (st->getPointerOperand() != copy || st->getValueOperand() == copy) return false;
                    continue;
                }
                const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst);
                if (ld == nullptr || leavingLoads.contains(ld)) return false;
                if (ld != site && !staysLocal(ld)) return false;
            }
        }
        return true;
    }

void LLVMBackend::ResolveOwnedReleaseGates()
{
        ResolveAliasedReleases();
        ResolveChainKeptReleases();
        // '??' fallback owners first: a bound owner is released only when no copy of its declared
        // pointer escapes (a return, a store, a retaining callee). Otherwise it stays leaked.
        std::vector<FallbackOwnerGate> fallbacks;
        fallbacks.swap(fallbackOwnerGates_);
        std::unordered_set<const llvm::Value*> handedOn;
        for (const auto& load : ownSlotLeavingLoads_)
            if (load) handedOn.insert(load);
        std::unordered_set<const llvm::Value*> flagGatedCleanups;
        for (const auto& load : ownFlagGatedCleanupLoads_)
            if (load) flagGatedCleanups.insert(load);
        ownFlagGatedCleanupLoads_.clear();
        for (const auto& gate : fallbacks)
        {
            auto* root = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Root);
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            const bool consumed = gate.AnyDeleteConsumes && fallbackDeletedRoots_.contains(root);
            const auto* owner = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Owner);
            if (root != nullptr && init != nullptr && owner != nullptr && !consumed
                && !FallbackSlotMayEscape(root, owner, handedOn, flagGatedCleanups))
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
        std::vector<OwnReleaseGate> pending;
        pending.swap(ownReleaseGates_);
        std::vector<OwnAdoptGate> adopts;
        adopts.swap(ownAdoptGates_);
        std::unordered_set<const llvm::Value*> leavingLoads;
        for (const auto& load : ownSlotLeavingLoads_)
            if (load) leavingLoads.insert(load);
        ownSlotLeavingLoads_.clear();
        struct SlotAliases
        {
            std::vector<const llvm::Instruction*> Points;
            std::unordered_set<const llvm::BasicBlock*> ReachedByEdge;   // >= 1 CFG edge from a point
            bool Always = false;
        };
        std::unordered_map<const llvm::AllocaInst*, SlotAliases> bySlot;
        auto aliasesOf = [&](const llvm::AllocaInst* slot) -> const SlotAliases&
        {
            auto it = bySlot.find(slot);
            if (it != bySlot.end()) return it->second;
            SlotAliases aliases;
            aliases.Points = OwnedSlotAliasPoints(slot, leavingLoads);
            std::vector<const llvm::BasicBlock*> work;
            for (const auto* point : aliases.Points)
            {
                if (point == slot) aliases.Always = true;
                for (const auto* succ : llvm::successors(point->getParent()))
                    if (aliases.ReachedByEdge.insert(succ).second) work.push_back(succ);
            }
            while (!work.empty())
            {
                const auto* bb = work.back();
                work.pop_back();
                for (const auto* succ : llvm::successors(bb))
                    if (aliases.ReachedByEdge.insert(succ).second) work.push_back(succ);
            }
            return bySlot.emplace(slot, std::move(aliases)).first->second;
        };
        // Flow-sensitive: an alias taken only after the site (never looping back to it)
        // cannot hold the block the site moves.
        auto aliasedAt = [&](const llvm::AllocaInst* slot, const llvm::Instruction* site)
        {
            const auto& aliases = aliasesOf(slot);
            if (aliases.Always || aliases.ReachedByEdge.contains(site->getParent())) return true;
            for (const auto* point : aliases.Points)
                if (point->getParent() == site->getParent() && point->comesBefore(site))
                    return true;
            return false;
        };
        // Orphan adoptions first: an adopter's later releases also answer to every local copy of
        // the block it took over (those copies may still be read after the release).
        std::vector<OwnOrphanAdoptGate> orphanGates;
        orphanGates.swap(ownOrphanAdoptGates_);
        std::unordered_set<const llvm::Value*> orphanDests;
        for (const auto& gate : orphanGates)
            if (gate.Dest) orphanDests.insert(gate.Dest);
        std::unordered_map<const llvm::AllocaInst*, std::unordered_set<const llvm::AllocaInst*>> orphanCopies;
        for (const auto& gate : orphanGates)
        {
            auto* owner = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Owner);
            auto* dest = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Dest);
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            auto* site = llvm::dyn_cast_or_null<llvm::LoadInst>(gate.Site);
            // An adopter's own abandoned block is never adopted again (one level only).
            if (owner == nullptr || dest == nullptr || init == nullptr || site == nullptr
                || orphanDests.contains(owner)) continue;
            std::unordered_set<const llvm::AllocaInst*> copies;
            if (!CollectOrphanCopySlots(owner, site, leavingLoads, copies)) continue;
            const auto* borrow = llvm::dyn_cast<llvm::AllocaInst>(site->getPointerOperand());
            if (borrow == nullptr || !copies.contains(borrow) || copies.contains(dest)
                || std::ranges::any_of(copies, [&](const auto* c) { return gate.OuterSlots.contains(c); }))
                continue;
            init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
            orphanCopies[dest].insert(copies.begin(), copies.end());
        }
        // Is `slot` read anywhere control can reach from `site` (later in its block, or any block
        // reachable from it, which covers a loop back to the site's own block)?
        auto readFrom = [&](const llvm::AllocaInst* slot, const llvm::Instruction* site)
        {
            std::unordered_set<const llvm::BasicBlock*> reach;
            std::vector<const llvm::BasicBlock*> work{ site->getParent() };
            while (!work.empty())
            {
                const auto* bb = work.back();
                work.pop_back();
                for (const auto* succ : llvm::successors(bb))
                    if (reach.insert(succ).second) work.push_back(succ);
            }
            for (const llvm::User* u : slot->users())
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(u))
                    if (reach.contains(ld->getParent())
                        || (ld->getParent() == site->getParent() && site->comesBefore(ld)))
                        return true;
            return false;
        };
        for (auto& gate : pending)
        {
            auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Slot);
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            auto* site = llvm::dyn_cast_or_null<llvm::Instruction>(gate.Site);
            if (slot == nullptr || init == nullptr || site == nullptr) continue;
            bool aliased = aliasedAt(slot, site);
            if (auto it = orphanCopies.find(slot); !aliased && it != orphanCopies.end())
                aliased = std::ranges::any_of(it->second, [&](const auto* c) { return readFrom(c, site); });
            if (!aliased)
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
        // An adopted block may also be reached through an alias of any slot it passed through.
        std::unordered_map<const llvm::AllocaInst*, std::vector<const llvm::AllocaInst*>> adoptedFrom;
        for (auto& gate : adopts)
        {
            auto* src = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Source);
            auto* dest = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Dest);
            if (src != nullptr && dest != nullptr) adoptedFrom[dest].push_back(src);
        }
        for (const auto& [dest, copies] : orphanCopies)
            adoptedFrom[dest].insert(adoptedFrom[dest].end(), copies.begin(), copies.end());
        for (auto& gate : adopts)
        {
            auto* src = llvm::dyn_cast_or_null<llvm::AllocaInst>(gate.Source);
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            auto* site = llvm::dyn_cast_or_null<llvm::Instruction>(gate.Site);
            if (src == nullptr || init == nullptr || site == nullptr) continue;
            std::unordered_set<const llvm::AllocaInst*> seen{ src };
            std::vector<const llvm::AllocaInst*> work{ src };
            bool aliased = false;
            while (!aliased && !work.empty())
            {
                const auto* slot = work.back();
                work.pop_back();
                if (slot->getFunction() != site->getFunction() || aliasedAt(slot, site))
                    aliased = true;
                else if (auto it = adoptedFrom.find(slot); it != adoptedFrom.end())
                    for (const auto* from : it->second)
                        if (seen.insert(from).second) work.push_back(from);
            }
            if (!aliased) init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
        ResolveDeferredCallReleaseGates();
    }

void LLVMBackend::ClearOwnFlag(const std::string& varName)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it == nullptr) continue;
            auto* flag = (*it).OwnFlag;
            if ((*it).OwnFlagActive && flag != nullptr && IsInsertBlockLive()
                && flag->getFunction() == builder->GetInsertBlock()->getParent())
                builder->CreateStore(builder->getInt1(false), flag);
            return;
        }
    }

size_t LLVMBackend::FrameObjectDepth(const llvm::AllocaInst* storage) const
{
        const auto* nv = FindVariableByStorage(storage);
        if (nv == nullptr) return 0;
        // A constructor builds its object in a frame slot registered as `this`; the object outlives the body.
        const bool constructedSelf = nv->TypeAndValue.Pointer && storage->getAllocatedType()->isStructTy();
        return constructedSelf ? 0 : nv->DeclarationScopeDepth;
}

size_t LLVMBackend::StorageOwnerDepth(const llvm::Value* destination) const
{
        const llvm::Value* root = destination == nullptr ? nullptr : destination->stripPointerCasts();
        while (const auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(root))
            root = gep->getPointerOperand()->stripPointerCasts();
        const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(root);
        return slot != nullptr ? FrameObjectDepth(slot) : 0;
}

// The object an address lies in: pointer casts and element steps stripped.
static const llvm::Value* AddressedObject(const llvm::Value* address)
{
        const llvm::Value* root = address->stripPointerCasts();
        while (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(root))
            root = gep->getPointerOperand()->stripPointerCasts();
        return root;
}

// A copy into a named local declared in an outer scope than the holder outlives it. Slots without a recorded
// declaration (temporaries, arguments) are followed, and nothing outlives a holder without one.
static std::function<bool(const llvm::AllocaInst*)> OutlivesHolder(
    const std::unordered_map<const llvm::Value*, size_t>& declDepths, const llvm::AllocaInst* holder)
{
        auto found = declDepths.find(holder);
        const size_t holderDepth = found != declDepths.end() ? found->second : 0;
        return [&declDepths, holderDepth](const llvm::AllocaInst* slot) {
            auto it = declDepths.find(slot);
            return it != declDepths.end() && it->second < holderDepth;
        };
}

// The one value a slot is ever given (null stores aside): a pointer local that is never re-pointed.
static const llvm::Value* OnlyStoredValue(const llvm::AllocaInst* slot)
{
        const llvm::Value* only = nullptr;
        for (const llvm::User* use : slot->users())
        {
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
            if (store == nullptr || store->getPointerOperand() != slot
                || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) continue;
            if (only != nullptr) return nullptr;
            only = store->getValueOperand();
        }
        return only;
}

// An i1 that only reads ownership flags no path ever sets: 0 or 1 when so, else -1.
static int UnsetFlagValue(const llvm::Value* value, int depth = 0)
{
        if (const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value)) return constant->isZero() ? 0 : 1;
        if (depth > 6) return -1;
        if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(read->getPointerOperand());
            if (slot == nullptr) return -1;
            for (const llvm::User* use : slot->users())
            {
                if (llvm::isa<llvm::LoadInst>(use)) continue;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                if (store == nullptr || UnsetFlagValue(store->getValueOperand(), depth + 4) != 0) return -1;
            }
            return 0;
        }
        const auto* op = llvm::dyn_cast<llvm::Instruction>(value);
        if (op == nullptr) return -1;
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(op))
        {
            const int which = UnsetFlagValue(select->getCondition(), depth + 1);
            const int yes = UnsetFlagValue(select->getTrueValue(), depth + 1);
            const int no = UnsetFlagValue(select->getFalseValue(), depth + 1);
            if (which >= 0) return which == 1 ? yes : no;
            return yes == no ? yes : -1;
        }
        if (op->getOpcode() != llvm::Instruction::And && op->getOpcode() != llvm::Instruction::Or
            && op->getOpcode() != llvm::Instruction::Xor) return -1;
        const int left = UnsetFlagValue(op->getOperand(0), depth + 1);
        const int right = UnsetFlagValue(op->getOperand(1), depth + 1);
        if (op->getOpcode() == llvm::Instruction::Xor) return left < 0 || right < 0 ? -1 : left ^ right;
        const int decides = op->getOpcode() == llvm::Instruction::And ? 0 : 1;
        if (left == decides || right == decides) return decides;
        return left < 0 || right < 0 ? -1 : 1 - decides;
    }

// An owner's release that its flags never let run (a cursor reassigned in a loop owns nothing): no path from
// the entry reaches it without an edge those flags rule out.
static bool ReleaseNeverRuns(const llvm::Instruction* release)
{
        const llvm::BasicBlock* entry = &release->getFunction()->getEntryBlock();
        std::vector<const llvm::BasicBlock*> work{ release->getParent() };
        std::unordered_set<const llvm::BasicBlock*> seen{ release->getParent() };
        for (size_t i = 0; i < work.size(); i++)
        {
            if (work[i] == entry || seen.size() > 64) return false;
            for (const llvm::BasicBlock* above : llvm::predecessors(work[i]))
            {
                const auto* branch = llvm::dyn_cast<llvm::BranchInst>(above->getTerminator());
                if (branch != nullptr && branch->isConditional() && branch->getSuccessor(0) != branch->getSuccessor(1))
                {
                    const int taken = UnsetFlagValue(branch->getCondition());
                    if (taken >= 0 && branch->getSuccessor(taken == 1 ? 0 : 1) != work[i]) continue;
                }
                if (seen.insert(above).second) work.push_back(above);
            }
        }
        return true;
    }

// The constant byte offset of an address step, and whether it names one field of a struct.
static bool ConstantStep(const llvm::DataLayout& layout, const llvm::GEPOperator* step, int64_t& offset, bool& field)
{
        // `gep %S, p, 0, k`, the common member and element shape, without the general walk.
        const auto* first = step->getNumIndices() == 2 ? llvm::dyn_cast<llvm::ConstantInt>(step->getOperand(1)) : nullptr;
        const auto* member = first != nullptr ? llvm::dyn_cast<llvm::ConstantInt>(step->getOperand(2)) : nullptr;
        if (member != nullptr && first->isZero())
        {
            if (auto* record = llvm::dyn_cast<llvm::StructType>(step->getSourceElementType()))
            {
                field = true;
                offset = layout.getStructLayout(record)->getElementOffset(
                    static_cast<unsigned>(member->getZExtValue())).getFixedValue();
                return true;
            }
            if (auto* array = llvm::dyn_cast<llvm::ArrayType>(step->getSourceElementType()))
            {
                offset = member->getSExtValue()
                    * static_cast<int64_t>(layout.getTypeAllocSize(array->getElementType()).getFixedValue());
                return true;
            }
        }
        llvm::APInt constant(64, 0);
        if (!step->accumulateConstantOffset(layout, constant)) return false;
        offset = constant.getSExtValue();
        for (auto it = llvm::gep_type_begin(step), end = llvm::gep_type_end(step); it != end; ++it)
            field = it.isStruct();
        return true;
    }

/*
 * Whether the block a chain stored into `holder` can still be reached, or is already freed, when the holder
 * dies: it is returned, deleted, or copied into storage that outlives the holder. Only reads that overlap the
 * chained field are followed. An argument counts when the callee may keep it (`judgeCalls`: bodies are
 * lowered); a readable CFlat body is walked the same way. `holder` is null inside a callee, whose locals die
 * with the call and whose return hands the block back.
 */
bool LLVMBackend::HolderRefEscapes(const HolderRef& root, const llvm::AllocaInst* holder,
                                   std::vector<HolderRef>* handedBack, int64_t elementAt, bool judgeCalls, int depth)
{
        const llvm::DataLayout& layout = module->getDataLayout();
        std::function<bool(const llvm::AllocaInst*)> outlives;
        if (holder != nullptr) outlives = OutlivesHolder(localScopeDepth_, holder);
        llvm::DenseMap<const llvm::Value*, llvm::SmallVector<HolderRef, 1>> seen;
        std::vector<HolderRef> work;
        bool escaped = false;
        auto push = [&](const llvm::Value* value, unsigned level, int64_t at, unsigned locals) {
            if (level > 7) { escaped = true; return; }
            auto& states = seen[value];
            // A pointer stepped in a loop never settles on one offset.
            if (states.size() >= 8) at = -1;
            const HolderRef ref{ value, level, at, locals & 255u };
            if (std::ranges::any_of(states, [&](const HolderRef& have) {
                    return have.Level == ref.Level && have.At == ref.At && have.Locals == ref.Locals; })) return;
            states.push_back(ref);
            work.push_back(ref);
        };
        auto ownStorage = [](const HolderRef& ref) { return ref.Level > 0 && (ref.Locals & 1u) != 0; };
        // The object a `this` / holder pointer names now also carries the ref: at `level` loads from `object`.
        auto intoObject = [&](const llvm::Value* object, unsigned level, int64_t at, unsigned locals) {
            if (llvm::isa<llvm::AllocaInst>(object)) { push(object, level, at, locals); return true; }
            // Through the `this` argument, or through a pointer local that only ever named that object.
            const auto* read = llvm::dyn_cast<llvm::LoadInst>(object);
            const auto* pointer = read == nullptr ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(read->getPointerOperand());
            const llvm::Value* named = pointer == nullptr ? nullptr : OnlyStoredValue(pointer);
            const bool own = object == root.Value
                || (named != nullptr && (holder != nullptr ? pointer == holder : named == root.Value));
            if (!own)
            {
                // A block created here and named by one local: every place it was stored is among its uses.
                const llvm::Value* block = IsRawNewResult(object) ? object : named;
                if (block == nullptr || !IsRawNewResult(block)) return false;
                push(block->stripPointerCasts(), level, at, locals & ~1u);
                return true;
            }
            if (holder != nullptr ? root.Level != 2 : root.Level != 1) return false;
            if (object == root.Value) push(object, level, at, locals);
            else push(pointer, level + 1, at, (locals << 1) | 1u);
            // The caller of a callee learns which field of its object was written.
            if (handedBack != nullptr) handedBack->push_back({ nullptr, level, at, locals });
            return true;
        };
        // The ref is copied to `address`: a local is followed, anything longer-lived keeps the block.
        auto storeInto = [&](const llvm::Value* address, const HolderRef& ref, bool aggregate) {
            // A whole local is the common target: it needs no walk to its base and offset.
            const llvm::Value* object = address;
            int64_t to = 0;
            if (!llvm::isa<llvm::AllocaInst>(address))
            {
                llvm::APInt offset(64, 0);
                const llvm::Value* base = address->stripAndAccumulateConstantOffsets(layout, offset, true);
                object = AddressedObject(address);
                to = base == object ? offset.getSExtValue() : -1;
            }
            int64_t at = ref.At;
            if (ref.Level == 0) at = to < 0 || (aggregate && ref.At < 0) ? -1 : to + (aggregate ? ref.At : 0);
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(object))
            {
                if (slot != holder && !ownStorage(ref) && holder != nullptr && outlives(slot)) escaped = true;
                else push(slot, ref.Level + 1, at, (ref.Locals << 1) | 1u);
            }
            else if (!intoObject(object, ref.Level + 1, at, (ref.Locals << 1) | 1u) && !ownStorage(ref)) escaped = true;
        };
        push(root.Value, root.Level, root.At, root.Locals);
        for (size_t i = 0; i < work.size() && !escaped; i++)
        {
            const HolderRef ref = work[i];
            const llvm::Value* node = ref.Value;
            for (const llvm::Use& edge : node->uses())
            {
                if (escaped) break;
                const llvm::User* use = edge.getUser();
                if (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(use))
                {
                    if (gep->getPointerOperand() != node) continue;
                    int64_t at = ref.At;
                    if (ref.Level == 1 && at >= 0)
                    {
                        int64_t offset = 0;
                    bool field = false;
                    if (!ConstantStep(layout, llvm::cast<llvm::GEPOperator>(gep), offset, field)) at = -1;
                    else
                    {
                        at -= offset;
                        // The address of another field cannot reach the chained one.
                        if (field && (at < 0 || at >= static_cast<int64_t>(
                                layout.getTypeAllocSize(gep->getResultElementType()).getFixedValue()))) continue;
                        if (at < 0) at = -1;
                    }
                }
                push(gep, ref.Level, at, ref.Locals);
                }
                else if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                {
                    // Only a pointer or an aggregate can carry the block; what the block itself holds is not it.
                    llvm::Type* loaded = read->getType();
                    if (read->getPointerOperand() != node || ref.Level == 0
                        || (!loaded->isPointerTy() && !loaded->isAggregateType())) continue;
                    // Offset 0 overlaps any load, so the common case asks no layout.
                    if (ref.Level == 1 && ref.At > 0
                        && ref.At >= static_cast<int64_t>(layout.getTypeStoreSize(loaded).getFixedValue())) continue;
                    push(read, ref.Level - 1, ref.At, ref.Locals >> 1);
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    if (store->getValueOperand() == node)
                        storeInto(store->getPointerOperand(), ref, node->getType()->isAggregateType());
                }
                else if (llvm::isa<llvm::ReturnInst>(use))
                {
                    if (handedBack != nullptr) handedBack->push_back(ref);
                    else if (!ownStorage(ref)) escaped = true;
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    if (const auto* copy = llvm::dyn_cast<llvm::MemTransferInst>(call))
                    {
                        if (ref.Level > 0 && copy->getSource()->stripPointerCasts() == node)
                            storeInto(copy->getDest(), { node, ref.Level - 1, ref.At, ref.Locals >> 1 }, true);
                        continue;
                    }
                    if (llvm::isa<llvm::IntrinsicInst>(call) || !call->isArgOperand(&edge)) continue;
                    const unsigned index = call->getArgOperandNo(&edge);
                    const llvm::Function* callee = call->getCalledFunction();
                    const llvm::StringRef name = callee != nullptr ? callee->getName() : llvm::StringRef();
                    // Deleting the block is a hand-over; deleting the object holding it is not.
                    if (name.starts_with("_operator delete") || name.starts_with("__cflat_opdelete") || name == "free")
                    {
                        escaped = ref.Level == 0 && !ReleaseNeverRuns(call);
                        continue;
                    }
                    if (name.starts_with("_~") || name.ends_with(".dtordeferred") || name.ends_with(".dtorfull")
                        || name.ends_with(".dtormembers")) continue;
                    // unique<T>::reset takes the block over into the owning local: it lives as long as that local.
                    if (name.starts_with("_reset$") && name.contains("unique") && index > 0)
                    {
                        const auto* owner = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0)->stripPointerCasts());
                        if (owner != nullptr) { storeInto(owner, ref, node->getType()->isAggregateType()); continue; }
                    }
                    if (!judgeCalls) continue;
                    if (callee == nullptr)
                    {
                        if (index != 0 || call->getMetadata("cflat.iface-dispatch") == nullptr
                            || InterfaceDispatchMayRetainReceiver(call, 0)) escaped = true;
                        continue;
                    }
                    const auto* symbol = FindSymbolForFunction(callee);
                    // A core container instance is library code too: its buffer handling is not the holder's block.
                const bool library = symbol != nullptr && (symbol->IsCxx || symbol->IsCoreLibraryFunction
                    || (symbol->IsMethod && !symbol->Parameters.empty()
                        && gts.coreGenericTemplates.count(std::string(MangledBase(symbol->Parameters[0].TypeName))) != 0));
                    // A core or C++ member keeps nothing of the holder's own storage, but may hand back into it.
                    if (library && ownStorage(ref))
                    {
                        const int64_t at = elementAt >= 0 ? elementAt : ref.At;
                        if (call->getType()->isPointerTy() || call->getType()->isAggregateType())
                        {
                            push(call, 1, at, 0);
                            if (!symbol->ReturnsAlias || call->getType()->isAggregateType()) push(call, 0, at, 0);
                        }
                        else if (call->arg_size() > 1 && index != 0 && call->paramHasAttr(0, llvm::Attribute::StructRet))
                            storeInto(call->getArgOperand(0), { call, 0, at, 0 }, true);
                        continue;
                    }
                    if (!CalleeMayRetainArgument(callee, index)) continue;
                    if (library || depth >= 6 || index >= callee->arg_size() || !FunctionBodyIsComplete(callee))
                    {
                        escaped = true;
                        continue;
                    }
                    // The entry stays "escapes" while it is being walked, so recursion is judged conservatively.
                    auto [it, first] = holderCalleeVerdicts_.try_emplace({ callee, index, ref.Level, ref.At, ref.Locals });
                    if (first)
                    {
                        std::vector<HolderRef> back;
                        const bool kept = HolderRefEscapes({ callee->getArg(index), ref.Level, ref.At, ref.Locals },
                                                           nullptr, &back, ref.At, true, depth + 1);
                        it->second = { kept, std::move(back) };
                    }
                    if (it->second.Escapes) escaped = true;
                    else for (const HolderRef& back : it->second.HandedBack)
                    {
                        if (back.Value != nullptr) push(call, back.Level, back.At, back.Locals);
                        else if (!intoObject(AddressedObject(call->getArgOperand(index)), back.Level, back.At, back.Locals))
                            escaped = true;
                    }
                }
                else if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(use))
                {
                    int64_t at = ref.At;
                    if (ref.Level == 0 && at >= 0)
                    {
                        llvm::Type* type = extract->getAggregateOperand()->getType();
                        for (unsigned member : extract->indices())
                            if (auto* record = llvm::dyn_cast<llvm::StructType>(type))
                            {
                                at -= static_cast<int64_t>(layout.getStructLayout(record)->getElementOffset(member).getFixedValue());
                                type = record->getElementType(member);
                            }
                            else
                            {
                                type = llvm::cast<llvm::ArrayType>(type)->getElementType();
                                at -= static_cast<int64_t>(member * layout.getTypeAllocSize(type).getFixedValue());
                            }
                        if (at < 0 || at >= static_cast<int64_t>(layout.getTypeAllocSize(type).getFixedValue())) continue;
                    }
                    push(extract, ref.Level, at, ref.Locals);
                }
                else if (llvm::isa<llvm::InsertValueInst>(use))
                    push(use, ref.Level, ref.Level == 0 ? -1 : ref.At, ref.Locals);
                else if (llvm::isa<llvm::SelectInst, llvm::PHINode>(use))
                    push(use, ref.Level, ref.At, ref.Locals);
            }
        }
        return escaped;
}

bool LLVMBackend::SettledHolderEscapes(const llvm::AllocaInst* holder, unsigned level, int64_t at, int64_t elementAt)
{
        auto [it, first] = holderVerdicts_.try_emplace({ holder, level, at, elementAt });
        if (first) it->second = HolderRefEscapes({ holder, level, at, 1u }, holder, nullptr, elementAt, true, 0);
        return it->second;
    }

// A struct on the way to the chained field whose destructor frees or keeps it owns the block.
bool LLVMBackend::DestructorKeepsField(const llvm::Value* destination)
{
        const llvm::DataLayout& layout = module->getDataLayout();
        // Offset of the field in the struct reached so far, walking the address from the field outwards.
        int64_t at = 0;
        for (auto* step = llvm::dyn_cast_or_null<llvm::GEPOperator>(destination); step != nullptr;
             step = llvm::dyn_cast<llvm::GEPOperator>(step->getPointerOperand()))
        {
            struct Index { llvm::StructType* Record; const llvm::Value* Operand; int64_t Stride; };
            std::vector<Index> path;
            for (auto it = llvm::gep_type_begin(step), end = llvm::gep_type_end(step); it != end; ++it)
                path.push_back({ it.getStructTypeOrNull(), it.getOperand(), it.isStruct() ? 0
                    : static_cast<int64_t>(it.getSequentialElementStride(layout).getFixedValue()) });
            for (size_t i = path.size(); i-- > 0;)
            {
                auto [record, operand, stride] = path[i];
                const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
                if (record == nullptr)
                {
                    at = constant == nullptr || at < 0 ? -1 : at + constant->getSExtValue() * stride;
                    continue;
                }
                if (at >= 0)
                    at += static_cast<int64_t>(layout.getStructLayout(record)->getElementOffset(
                        static_cast<unsigned>(constant->getZExtValue())).getFixedValue());
                for (const auto& [name, ds] : dataStructures)
                {
                    if (ds.StructType != record || ds.Destructor == nullptr || ds.Destructor->arg_size() != 1
                        || !FunctionBodyIsComplete(ds.Destructor)) continue;
                    auto [it, first] = holderCalleeVerdicts_.try_emplace({ ds.Destructor, 0u, 1u, at, 1u });
                    if (first)
                    {
                        std::vector<HolderRef> back;
                        it->second.Escapes = HolderRefEscapes({ ds.Destructor->getArg(0), 1, at, 1 }, nullptr, &back,
                                                              at, true, 1);
                    }
                    if (it->second.Escapes) return true;
                    break;
                }
            }
        }
        return false;
}

bool LLVMBackend::ReturnsOnlyItsArguments(const llvm::Function* fn, std::set<unsigned>& indexes, int depth) const
{
        const auto* symbol = fn == nullptr || depth > 6 ? nullptr : FindSymbolForFunction(fn);
        // Core bodies are only present on a cold cache, so they are never read.
        if (symbol == nullptr || symbol->IsCxx || symbol->IsCoreLibraryFunction || symbol->Recipe.hasLowering
            || fn->isDeclaration() || fn == currentFunction || !fn->getReturnType()->isPointerTy()) return false;
        std::vector<const llvm::Value*> values;
        for (const auto& block : *fn)
        {
            const auto* terminator = cflat_llvm::GetTerminatorOrNull(&block);
            if (terminator == nullptr) return false;
            if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(terminator)) values.push_back(ret->getReturnValue());
        }
        std::unordered_set<const llvm::Value*> seen;
        while (!values.empty())
        {
            const llvm::Value* value = AddressedObject(values.back());
            values.pop_back();
            if (llvm::isa<llvm::ConstantPointerNull>(value) || !seen.insert(value).second) continue;
            if (const auto* argument = llvm::dyn_cast<llvm::Argument>(value))
                indexes.insert(argument->getArgNo());
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                values.insert(values.end(), phi->value_op_begin(), phi->value_op_end());
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                values.insert(values.end(), { select->getTrueValue(), select->getFalseValue() });
            else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            {
                std::set<unsigned> forwarded;
                if (!ReturnsOnlyItsArguments(call->getCalledFunction(), forwarded, depth + 1)) return false;
                for (unsigned index : forwarded)
                {
                    if (index >= call->arg_size()) return false;
                    values.push_back(call->getArgOperand(index));
                }
            }
            else
            {
                // Only a read of a local pointer whose every write is visible can be traced further.
                const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                const auto* slot = load == nullptr ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
                if (slot == nullptr || !slot->getAllocatedType()->isPointerTy()) return false;
                for (const llvm::User* user : slot->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (store == nullptr || store->getPointerOperand() != slot) return false;
                    values.push_back(store->getValueOperand());
                }
            }
        }
        return !indexes.empty();
}

bool LLVMBackend::ReturnsElementStoredByValue(const llvm::Function* fn) const
{
        const auto* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
        if (symbol == nullptr || !symbol->IsMethod || !symbol->ReturnsAlias || symbol->Parameters.empty()) return false;
        const TypeAndValue& element = symbol->ReturnType;
        const std::string& container = symbol->Parameters[0].TypeName;
        // Only core templates are known to own their buffer; a user container may view foreign storage.
        if (element.Pointer || element.IsArrayView || element.IsInterface
            || gts.coreGenericTemplates.count(std::string(MangledBase(container))) == 0) return false;
        // A container keeps a buffer of its element type; a cursor into another container does not.
        auto layout = dataStructures.find(container);
        return layout != dataStructures.end()
            && std::ranges::any_of(layout->second.StructFields, [&](const auto& field) {
                return field.TypeName == element.TypeName && field.ValuePointerDepth() == 1 && !field.IsArrayView; });
}

bool LLVMBackend::HoldsNoAddress(const llvm::Value* value, int depth) const
{
        if (!TypeHoldsPointer(value->getType())) return true;
        if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value))
        {
            if (constant->isNullValue() || llvm::isa<llvm::UndefValue>(constant)) return true;
            return !constant->getType()->isPointerTy()
                && std::ranges::all_of(constant->operands(), [&](const llvm::Use& part) {
                    return HoldsNoAddress(part.get(), depth); });
        }
        // A default value: the callee builds it in one frame slot and only ever writes such values into it.
        const auto* call = llvm::dyn_cast<llvm::CallBase>(value);
        const llvm::Function* callee = call != nullptr && depth < 6 ? call->getCalledFunction() : nullptr;
        const auto* symbol = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
        if (symbol == nullptr || symbol->IsCxx || symbol->IsCoreLibraryFunction || callee->isDeclaration()
            || callee == currentFunction) return false;
        for (const auto& block : *callee)
        {
            const auto* terminator = cflat_llvm::GetTerminatorOrNull(&block);
            if (terminator == nullptr) return false;
            const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(terminator);
            if (ret == nullptr) continue;
            if (ret->getReturnValue() == nullptr) return false;
            if (HoldsNoAddress(ret->getReturnValue(), depth + 1)) continue;
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(ret->getReturnValue());
            const auto* slot = load == nullptr ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot == nullptr) return false;
            std::vector<const llvm::Value*> addresses{ slot };
            while (!addresses.empty())
            {
                const llvm::Value* address = addresses.back();
                addresses.pop_back();
                for (const llvm::User* user : address->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (llvm::isa<llvm::GEPOperator>(user)) { addresses.push_back(user); continue; }
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (store == nullptr || store->getPointerOperand() != address
                        || !HoldsNoAddress(store->getValueOperand(), depth + 1)) return false;
                }
            }
        }
        return true;
}

/*
 * The objects `destination` may lie in, followed through visible writes only. A bound is given only on proof
 * that every one of them dies with a local; whatever is not proven outlives every local (0), so the block
 * leaks instead of being freed under the destination.
 * With `site` (the walk is over, the scopes are gone) the writes that can come round to it are judged again;
 * `anyOrder` judges every write in the function instead, a cheap first answer that never proves too much.
 */
size_t LLVMBackend::ChainDestinationDepth(const llvm::Value* destination, ChainBindings& bindings,
                                          const llvm::Instruction* site, bool anyOrder) const
{
        // A local's own storage, or the heap block an owning pointer local releases; offset -1 = not known.
        struct Place
        {
            const llvm::AllocaInst* slot;
            bool ownedBlock;
            int64_t offset;
            bool operator<(const Place& other) const
            {
                return std::tie(slot, ownedBlock, offset) < std::tie(other.slot, other.ownedBlock, other.offset);
            }
        };
        using Places = std::set<Place>;
        const llvm::DataLayout& layout = module->getDataLayout();
        std::map<const llvm::Value*, Places> known;
        std::unordered_set<const llvm::Value*> visited;
        bool proven = true;
        bool grew = true;
        int round = 0;
        std::function<const Places&(const llvm::Value*)> rootPlaces;
        auto bindingOf = [&](const llvm::AllocaInst* slot) -> const ChainBinding& {
            auto [it, first] = bindings.try_emplace(slot);
            // A local the walk did not trace the destination through: nothing is known about it any more.
            if (first) it->second.Unknown = site != nullptr;
            if (it->second.Unknown) proven = false;
            if (!first || site != nullptr) return it->second;
            it->second.ObjectDepth = FrameObjectDepth(slot);
            if (const auto* nv = FindVariableByStorage(slot))
            {
                it->second.Named = true;
                it->second.Depth = nv->DeclarationScopeDepth;
                it->second.OwnFlag = nv->OwnFlag;
                it->second.OwnsBlock = (nv->IsOwning || nv->IsNewAllocated) && slot->getAllocatedType()->isPointerTy();
                it->second.OwnsArgument = nv->TypeAndValue.IsMove && !nv->AdoptedParamOwner;
            }
            return it->second;
        };
        // Blocks from which `site` is reached with nothing writing `slot` whole in between (its declaration, a new
        // value); mapped to the write that ends the path inside the block, or null for all of it.
        using Reach = std::unordered_map<const llvm::BasicBlock*, const llvm::StoreInst*>;
        std::unordered_map<const llvm::AllocaInst*, Reach> reaches;
        std::unordered_map<const llvm::AllocaInst*, std::unordered_map<const llvm::BasicBlock*, std::vector<const llvm::StoreInst*>>> wholeWrites;
        auto lastWrite = [&](const llvm::AllocaInst* slot, const llvm::BasicBlock* block, const llvm::Instruction* before) {
            auto [it, first] = wholeWrites.try_emplace(slot);
            if (first)
                for (const llvm::User* user : slot->users())
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == slot
                        && store->getValueOperand()->getType() == slot->getAllocatedType())
                        it->second[store->getParent()].push_back(store);
            const llvm::StoreInst* last = nullptr;
            if (auto writes = it->second.find(block); writes != it->second.end())
                for (const auto* store : writes->second)
                    if ((before == nullptr || store->comesBefore(before)) && (last == nullptr || last->comesBefore(store)))
                        last = store;
            return last;
        };
        // Only the local the destination reads is read at `site`. One further back was read earlier in the body, so a
        // value overwritten before `site` may still be in the destination: every write that comes round counts.
        const llvm::Value* direct = destination == nullptr ? nullptr : AddressedObject(destination);
        if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(direct)) direct = AddressedObject(load->getPointerOperand());
        auto reachesSite = [&](const llvm::User* user, const llvm::AllocaInst* slot) {
            const auto* write = llvm::dyn_cast<llvm::Instruction>(user);
            if (site == nullptr || anyOrder || write == nullptr) return true;
            const llvm::BasicBlock* here = site->getParent();
            const llvm::StoreInst* above = slot == direct ? lastWrite(slot, here, site) : nullptr;
            if (write->getParent() == here && write->comesBefore(site) && (above == nullptr || !write->comesBefore(above)))
                return true;
            auto [it, first] = reaches.try_emplace(slot);
            if (first && above == nullptr)
            {
                std::vector<const llvm::BasicBlock*> work(llvm::pred_begin(here), llvm::pred_end(here));
                while (!work.empty())
                {
                    const llvm::BasicBlock* block = work.back();
                    work.pop_back();
                    if (it->second.contains(block)) continue;
                    const llvm::StoreInst* end = slot == direct ? lastWrite(slot, block, nullptr) : nullptr;
                    it->second[block] = end;
                    if (end == nullptr) work.insert(work.end(), llvm::pred_begin(block), llvm::pred_end(block));
                }
            }
            auto block = it->second.find(write->getParent());
            return block != it->second.end() && (block->second == nullptr || !write->comesBefore(block->second));
        };
        auto placesOf = [&](const llvm::Value* address, bool sameOffset = true) {
            llvm::APInt offset(64, 0);
            const llvm::Value* base = address->stripAndAccumulateConstantOffsets(layout, offset, /*AllowNonInbounds*/ true);
            const llvm::Value* root = AddressedObject(base);
            // A pointer stepped in a loop never settles on one offset.
            const bool constantOffset = sameOffset && root == base && round < 3;
            Places result;
            for (Place place : rootPlaces(root))
            {
                place.offset = constantOffset && place.offset >= 0 ? place.offset + offset.getSExtValue() : -1;
                result.insert(place);
            }
            return result;
        };
        // What the pointers stored at `place` point at; every write that can reach the object must be visible.
        auto addStored = [&](const Place& place, Places& out) {
            std::vector<const llvm::Value*> addresses;
            std::unordered_set<const llvm::Value*> seen;
            auto follow = [&](const llvm::Value* address) { if (seen.insert(address).second) addresses.push_back(address); };
            // The address kept in a pointer local: writes through its reads count as well.
            auto followReads = [&](const llvm::AllocaInst* pointer) {
                for (const llvm::User* use : pointer->users())
                    if (!reachesSite(use, place.slot)) continue;
                    else if (llvm::isa<llvm::LoadInst>(use)) follow(use);
                    else if (const auto* write = llvm::dyn_cast<llvm::StoreInst>(use);
                             write == nullptr || write->getPointerOperand() != pointer) proven = false;
            };
            if (!place.ownedBlock) follow(place.slot);
            else
            {
                followReads(place.slot);
                for (const llvm::User* use : place.slot->users())
                {
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                    const auto* made = store == nullptr ? nullptr : llvm::dyn_cast<llvm::CallBase>(store->getValueOperand());
                    if (store == nullptr || !reachesSite(store, place.slot)
                        || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) continue;
                    // A block is followed from the `new` that initialized it whole.
                    if (made == nullptr || std::ranges::none_of(made->users(), [&](const llvm::User* user) {
                            const auto* init = llvm::dyn_cast<llvm::StoreInst>(user);
                            return init != nullptr && init->getPointerOperand() == made
                                && init->getValueOperand()->getType()->isStructTy(); })) proven = false;
                    else follow(made);
                }
            }
            for (size_t i = 0; i < addresses.size() && proven; i++)
                for (const llvm::User* user : addresses[i]->users())
                {
                    if (llvm::isa<llvm::LoadInst, llvm::ICmpInst>(user)) continue;
                    if (llvm::isa<llvm::GEPOperator>(user)) { follow(user); continue; }
                    if (!reachesSite(user, place.slot)) continue;
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (store == nullptr) { proven = false; return; }
                    const llvm::Value* value = store->getValueOperand();
                    if (value == addresses[i])
                    {
                        const auto* pointer = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                        if (pointer == nullptr || !pointer->getAllocatedType()->isPointerTy()) { proven = false; return; }
                        followReads(pointer);
                        continue;
                    }
                    if (!value->getType()->isPointerTy())
                    {
                        if (!HoldsNoAddress(value)) proven = false;
                        continue;
                    }
                    // A run-time index on either side, or a write through a pointer, may name the same place.
                    llvm::APInt offset(64, 0);
                    if (store->getPointerOperand()->stripAndAccumulateConstantOffsets(layout, offset, true) == place.slot
                        && place.offset >= 0 && offset != static_cast<uint64_t>(place.offset)) continue;
                    out.merge(placesOf(value));
                }
        };
        // Read and then nulled in one block: the local moved its block out.
        auto movedOut = [&](const llvm::AllocaInst* slot, const llvm::LoadInst* only) {
            return std::ranges::any_of(slot->users(), [&](const llvm::User* use) {
                const auto* nulled = llvm::dyn_cast<llvm::StoreInst>(use);
                return nulled != nullptr && llvm::isa<llvm::ConstantPointerNull>(nulled->getValueOperand())
                    && (only != nullptr || reachesSite(nulled, slot))
                    && std::ranges::any_of(slot->users(), [&](const llvm::User* other) {
                        const auto* read = llvm::dyn_cast<llvm::LoadInst>(other);
                        return read != nullptr && (only == nullptr || read == only)
                            && read->getParent() == nulled->getParent() && read->comesBefore(nulled); }); });
        };
        // A fresh block the receiver owns: `new`, or a call that hands one over.
        auto isAllocation = [&](const llvm::Value* value) {
            const auto* call = llvm::dyn_cast<llvm::CallBase>(value);
            return call != nullptr && (IsRawNewResult(call) || CalleeReturnsOwned(call->getCalledFunction()));
        };
        // The unnamed slot a `??` joins its arms in.
        auto joinTemp = [&](const llvm::Value* value) -> const llvm::AllocaInst* {
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            const auto* temp = load == nullptr ? nullptr : llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            return temp != nullptr && temp->getAllocatedType()->isPointerTy() && !bindingOf(temp).Named ? temp : nullptr;
        };
        // What an owning local points at: its own block only where its own allocation was stored, else whatever it was given.
        auto addHeld = [&](const llvm::AllocaInst* slot, Places& out) {
            std::vector<const llvm::Value*> values;
            for (const llvm::User* use : slot->users())
            {
                if (llvm::isa<llvm::LoadInst>(use) || !reachesSite(use, slot)) continue;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                if (store == nullptr || store->getPointerOperand() != slot) { proven = false; return; }
                values.push_back(store->getValueOperand());
            }
            std::unordered_set<const llvm::Value*> seen;
            while (!values.empty())
            {
                const llvm::Value* value = values.back();
                values.pop_back();
                if (!seen.insert(value).second) continue;
                // Each arm of a join counts for itself.
                if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                    values.insert(values.end(), phi->value_op_begin(), phi->value_op_end());
                else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                    values.insert(values.end(), { select->getTrueValue(), select->getFalseValue() });
                else if (llvm::isa<llvm::Argument>(value) ? bindingOf(slot).OwnsArgument : isAllocation(value))
                    out.insert({ slot, true, 0 });
                else if (const auto* temp = joinTemp(value))
                {
                    for (const llvm::User* use : temp->users())
                        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                            store != nullptr && store->getPointerOperand() == temp) values.push_back(store->getValueOperand());
                        else if (!llvm::isa<llvm::LoadInst>(use)) proven = false;
                }
                else
                    for (Place place : placesOf(value))
                    {
                        // A block moved in from another local is released by this one now.
                        const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                        if (place.ownedBlock && place.slot != slot && load != nullptr
                            && load->getPointerOperand() == place.slot && movedOut(place.slot, load)) place.slot = slot;
                        out.insert(place);
                    }
            }
        };
        rootPlaces = [&](const llvm::Value* root) -> const Places& {
            Places& places = known[root];
            if (!proven || llvm::isa<llvm::ConstantPointerNull>(root) || !visited.insert(root).second) return places;
            Places found;
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(root)) found.insert({ slot, false, 0 });
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(root))
            {
                found.merge(placesOf(select->getTrueValue()));
                found.merge(placesOf(select->getFalseValue()));
            }
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(root))
                for (const llvm::Value* incoming : phi->incoming_values()) found.merge(placesOf(incoming));
            else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(root))
            {
                std::set<unsigned> indexes;
                if (ReturnsElementStoredByValue(call->getCalledFunction())) indexes.insert(0);
                else if (!ReturnsOnlyItsArguments(call->getCalledFunction(), indexes))
                {
                    // A block still in the local that allocated it (`h->next = a = new N()`).
                    for (const llvm::User* use : call->users())
                        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                            store != nullptr && store->getValueOperand() == call && isAllocation(call))
                            if (const auto* made = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                                made != nullptr && made->getAllocatedType()->isPointerTy() && bindingOf(made).OwnsBlock)
                                found.insert({ made, true, 0 });
                    if (found.empty()) proven = false;
                }
                for (unsigned index : indexes)
                    if (index < call->arg_size() && call->getArgOperand(index)->getType()->isPointerTy())
                        found.merge(placesOf(call->getArgOperand(index), false));
                    else proven = false;
            }
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(root))
            {
                for (const Place& place : placesOf(load->getPointerOperand()))
                    if (place.ownedBlock || !bindingOf(place.slot).OwnsBlock) addStored(place, found);
                    else addHeld(place.slot, found);
            }
            else proven = false;
            const size_t before = places.size();
            places.merge(found);
            grew = grew || places.size() != before;
            return places;
        };
        // The block lives on elsewhere: its release was withheld, or the local moved it out.
        auto givenAway = [&](const ChainBinding& binding, const llvm::AllocaInst* slot) {
            return movedOut(slot, nullptr) || (binding.OwnFlag != nullptr
                && std::ranges::any_of(binding.OwnFlag->users(), [&](const llvm::User* use) {
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                    return store != nullptr && store->getMetadata("cflat.release-withheld") != nullptr
                        && reachesSite(store, slot); }));
        };
        Places targets;
        // Recursive structures (`t = t->next`) settle in a few rounds; one that does not is not proven.
        for (; destination != nullptr && proven && grew; round++)
        {
            grew = false;
            visited.clear();
            targets = placesOf(destination);
            if (round > 8) proven = false;
        }
        if (!proven || targets.empty()) return 0;
        size_t depth = static_cast<size_t>(-1);
        for (const Place& place : targets)
        {
            const ChainBinding& binding = bindingOf(place.slot);
            // A call is judged only once every body is lowered (`site` set); the emit-time answer is revisited there.
            auto* self = const_cast<LLVMBackend*>(this);
            const unsigned level = place.ownedBlock ? 2u : 1u;
            const bool escaped = site != nullptr
                ? self->SettledHolderEscapes(place.slot, level, place.offset, -1)
                : self->HolderRefEscapes({ place.slot, level, place.offset, 1u }, place.slot, nullptr, -1, false, 0);
            depth = std::min(depth, !place.ownedBlock ? (escaped ? 0 : binding.ObjectDepth)
                                    : (escaped || givenAway(binding, place.slot)) ? 0 : binding.Depth);
        }
        return proven ? depth : 0;
}

LLVMBackend::EscapeTarget LLVMBackend::ChainDestination(llvm::Value* destination) const
{
        EscapeTarget target(0);
        target.Destination = destination;
        target.Depth = ChainDestinationDepth(destination, target.Bindings, nullptr);
        return target;
}

llvm::Value* LLVMBackend::ChainMiddleSlot(const llvm::Value* value) const
{
        if (value == nullptr || llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::LoadInst>(value)) return nullptr;
        for (const llvm::User* user : value->users())
        {
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getValueOperand() != value) continue;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand()->stripPointerCasts());
            if (slot != nullptr && FindVariableByStorage(slot) != nullptr)
                return const_cast<llvm::AllocaInst*>(slot);
        }
        return nullptr;
}

llvm::Value* LLVMBackend::ChainStoredValue(llvm::Value* value) const
{
        while (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value))
        {
            if (!llvm::isa<llvm::AllocaInst>(load->getPointerOperand())) return value;
            llvm::StoreInst* stored = nullptr;
            for (auto* prior = load->getPrevNode(); prior != nullptr && stored == nullptr; prior = prior->getPrevNode())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(prior);
                    store != nullptr && store->getPointerOperand() == load->getPointerOperand())
                    stored = store;
            if (stored == nullptr) return value;
            value = stored->getValueOperand();
        }
        return value;
}

void LLVMBackend::WithholdJoinArmOwners(llvm::Value* joined, llvm::Value* destination, const EscapeTarget& target)
{
        for (auto* arm : JoinArmValues(joined))
        {
            if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm))
                WithholdEscapedOwner(load->getPointerOperand(), joined, target);
            else if (auto* slot = ChainMiddleSlot(arm))
                WithholdEscapedOwner(slot, joined, ChainDestination(destination));
        }
}

void LLVMBackend::WithholdCallRelayedOwners(llvm::Value* result, const EscapeTarget& target, const TypeAndValue& resultType)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(result == nullptr ? nullptr : result->stripPointerCasts());
        if (call == nullptr || !call->getType()->isPointerTy()) return;
        // A CFlat callee with a body whose every return is provably fresh (ReturnsFreshOnly) cannot relay its arguments.
        const llvm::Function* callee = call->getCalledFunction();
        const auto* symbol = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
        if (symbol != nullptr && !symbol->External && !symbol->IsCxx && !callee->isDeclaration()
            && symbol->ReturnsFreshOnly) return;
        for (unsigned i = 0; i < call->arg_size(); i++)
        {
                auto* load = llvm::dyn_cast<llvm::LoadInst>(call->getArgOperand(i)->stripPointerCasts());
                if (load == nullptr || !load->getType()->isPointerTy()) continue;
                const auto* arg = FindVariableByStorage(load->getPointerOperand());
                if (arg == nullptr || arg->TypeAndValue.TypeName != resultType.TypeName
                    || arg->TypeAndValue.ValuePointerDepth() != resultType.ValuePointerDepth()) continue;
                WithholdEscapedOwner(load->getPointerOperand(), nullptr, target);
        }
}

void LLVMBackend::WithholdEscapedOwner(llvm::Value* slot, llvm::Value* joined, const EscapeTarget& target)
{
        // An owning local, or an alias that borrows one (OwningLocalStorage), is the owner whose release is withheld.
        const auto* alias = FindVariableByStorage(slot);
        if (alias == nullptr || alias->BaseType == nullptr || !IsInsertBlockLive()) return;
        const auto hasSuppressedRuntimeOwner = [](const NamedVariable& nv) {
            return nv.BorrowSuppressedOwner && nv.OwnFlagActive && nv.OwnFlag != nullptr;
        };
        llvm::Value* ownerStorage = alias->IsOwning || alias->IsNewAllocated
            || hasSuppressedRuntimeOwner(*alias) ? slot
            : (alias->BorrowsOwningLocal ? alias->RarePtrs.get().OwningLocalStorage : nullptr);
        const auto* owner = ownerStorage != nullptr ? FindVariableByStorage(ownerStorage) : nullptr;
        if (owner == nullptr || !(owner->IsOwning || owner->IsNewAllocated
                || hasSuppressedRuntimeOwner(*owner))
            || !owner->OwnFlagActive || owner->OwnFlag == nullptr || owner->BaseType == nullptr
            || owner->OwnFlag->getFunction() != builder->GetInsertBlock()->getParent()) return;
        if (owner->DeclarationScopeDepth > target.Depth)
        {
                EmitWithheldRelease(*builder, owner->OwnFlag, slot, alias->BaseType, joined);
                return;
        }
        // Kept for now. A write further down a loop body can still repoint the destination before the next pass.
        if (target.Destination != nullptr && !builder->GetInsertBlock()->empty())
            chainKeptReleases_.push_back({ target, owner->OwnFlag, owner->DeclarationScopeDepth, slot, alias->BaseType, joined,
                                           joined != nullptr, &builder->GetInsertBlock()->back() });
}

void LLVMBackend::EmitWithheldRelease(llvm::IRBuilderBase& at, llvm::Value* ownFlag, llvm::Value* slot,
                                      llvm::Type* slotType, llvm::Value* joined)
{
        llvm::Value* kept = at.getInt1(false);
        // A join clears the flag only on the path where the joined value IS the alias's block.
        if (joined != nullptr)
        {
                llvm::Value* held = at.CreateLoad(slotType, slot, "join.held");
                // An interface owner and its join are fat values: the data pointer names the box.
                if (held->getType() == GetFatPtrType()) held = at.CreateExtractValue(held, { 1u });
                if (joined->getType() == GetFatPtrType()) joined = at.CreateExtractValue(joined, { 1u });
                auto* taken = at.CreateICmpEQ(at.CreatePointerBitCastOrAddrSpaceCast(joined, held->getType()),
                                              held, "join.taken");
                kept = at.CreateAnd(at.CreateLoad(at.getInt1Ty(), ownFlag, "join.own"), at.CreateNot(taken));
        }
        at.CreateStore(kept, ownFlag)->setMetadata("cflat.release-withheld", llvm::MDNode::get(*context, {}));
}

void LLVMBackend::NoteDeletedPointer(llvm::Value* pointer)
{
        if (llvm::isa<llvm::Instruction>(pointer) && pointer->getType()->isPointerTy())
            deletedPointers_.emplace_back(pointer);
}

void LLVMBackend::NoteBorrowingReset(const llvm::Value* receiver)
{
        llvm::BasicBlock* block = builder->GetInsertBlock();
        if (block == nullptr || receiver == nullptr) return;
        for (llvm::Instruction& made : llvm::reverse(*block))
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&made);
                call != nullptr && call->arg_size() >= 2 && call->getArgOperand(0) == receiver)
            {
                call->setMetadata("cflat.borrowing-reset", llvm::MDNode::get(*context, {}));
                return;
            }
}

static bool IsFreeingCallee(const llvm::Function* callee)
{
        const llvm::StringRef name = callee->getName();
        return name == "free" || name.starts_with("_operator delete") || name.starts_with("__cflat_opdelete");
}

// The closure body and capture index an address inside a new closure environment belongs to.
static const llvm::Function* CapturingClosure(const llvm::Value* address, const llvm::Value*& env, unsigned& field)
{
        const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(address);
        auto* record = step == nullptr ? nullptr : llvm::dyn_cast<llvm::StructType>(step->getSourceElementType());
        if (record == nullptr || !record->hasName() || !record->getName().starts_with("__closure_")
            || step->getNumIndices() != 2 || !llvm::isa<llvm::ConstantInt>(step->getOperand(2))) return nullptr;
        field = static_cast<unsigned>(llvm::cast<llvm::ConstantInt>(step->getOperand(2))->getZExtValue());
        // The environment pointer is masked (inttoptr, and, ptrtoint) before it is addressed.
        env = step->getPointerOperand();
        while (const auto* op = llvm::dyn_cast<llvm::Instruction>(env))
        {
            if (!llvm::isa<llvm::IntToPtrInst, llvm::PtrToIntInst>(op) && op->getOpcode() != llvm::Instruction::And) break;
            env = op->getOperand(0);
        }
        for (const llvm::User* use : env->users())
        {
            const auto* fat = llvm::dyn_cast<llvm::InsertValueInst>(use);
            if (fat == nullptr || fat->getInsertedValueOperand() != env) continue;
            const llvm::Value* code = llvm::FindInsertedValue(const_cast<llvm::Value*>(fat->getAggregateOperand()), { 0u });
            const auto* body = code == nullptr ? nullptr : llvm::dyn_cast<llvm::Function>(code->stripPointerCasts());
            if (body == nullptr) return nullptr;
            env = fat;
            return body;
        }
        return nullptr;
}

/*
 * The calls that can run a new closure `fat` while its environment is alive: direct ones, and calls that pass
 * it by value to a readable callee that only calls it. False when it goes anywhere else (kept, copied, returned).
 */
bool LLVMBackend::OnlyCalledLocally(const llvm::Value* fat, ClosureCalls& calls, int depth) const
{
        std::vector<const llvm::Value*> work{ fat };
        std::unordered_set<const llvm::Value*> seen{ fat };
        auto push = [&](const llvm::Value* value) { if (seen.insert(value).second) work.push_back(value); };
        for (size_t i = 0; i < work.size(); i++)
        {
            if (work.size() > 256) return false;
            for (const llvm::Use& edge : work[i]->uses())
            {
                const auto* use = llvm::dyn_cast<llvm::Instruction>(edge.getUser());
                if (use == nullptr) return false;
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    if (store->getPointerOperand() == work[i]) continue;
                    if (!llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) return false;
                    push(store->getPointerOperand());
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr)
                    {
                        // Called with its own environment last, or handed to somebody else's closure.
                        if (call->isCallee(&edge)) continue;
                        if (!call->isArgOperand(&edge) || call->getArgOperandNo(&edge) + 1 != call->arg_size()
                            || !work[i]->getType()->isPointerTy()) return false;
                        calls.push_back({ call, -1 });
                    }
                    else if (llvm::isa<llvm::IntrinsicInst>(call)) continue;
                    // A copy has an environment of its own: its calls are watched the same way, but only from here.
                    else if (callee->getName().starts_with("__closure_fat_ptr.copy")) { if (depth > 0) return false; push(call); }
                    // A callee that ends the closure ends its environment before the call returns.
                    else if (callee->getName().starts_with("__closure_fat_ptr.dtor")) { if (depth > 0) return false; }
                    else
                    {
                        ClosureCalls inner;
                        const unsigned index = call->isArgOperand(&edge) ? call->getArgOperandNo(&edge) : callee->arg_size();
                        if (depth > 3 || index >= callee->arg_size() || work[i]->getType()->isPointerTy()
                            || !FunctionBodyIsComplete(callee)
                            || !OnlyCalledLocally(callee->getArg(index), inner, depth + 1)) return false;
                        calls.push_back({ call, static_cast<int>(index) });
                    }
                }
                else if (llvm::isa<llvm::LoadInst, llvm::ExtractValueInst, llvm::PtrToIntInst, llvm::IntToPtrInst>(use)
                    || use->getOpcode() == llvm::Instruction::And) push(use);
                else if (!llvm::isa<llvm::ICmpInst>(use)) return false;
            }
        }
        return true;
}

// Argument `index` of the call binds a `move T*` parameter. A leading result slot has no parameter of its own,
// and a pointer parameter may be followed by its array count.
bool LLVMBackend::TakesPointerOver(const FunctionSymbol& symbol, const llvm::Function* callee, unsigned index) const
{
        unsigned at = callee->arg_size() > 0 && callee->hasParamAttribute(0, llvm::Attribute::StructRet) ? 1u : 0u;
        for (const auto& parameter : symbol.Parameters)
        {
            if (at == index) return parameter.IsMove && parameter.Pointer;
            if (at > index) return false;
            at += ParameterCarriesRawArrayCount(parameter) ? 2u : 1u;
        }
        return false;
}

/*
 * Whether any function the block reaches may free it. One walk over every body on the way, so recursive
 * callees need no special case. A `T**` whose target is assigned again owns what it now names: not a delete.
 */
bool LLVMBackend::WalkMayDeleteBlock(BlockWalk& walk, std::vector<BlockRef> work, bool ofCapture)
{
        llvm::DenseSet<std::pair<const llvm::Value*, unsigned>> seen;
        bool deleted = false;
        auto push = [&](const llvm::Value* value, unsigned level) {
            if (level <= 4 && seen.insert({ value, level }).second) work.push_back({ value, level });
        };
        for (const BlockRef& root : work) seen.insert({ root.Value, root.Level });
        for (size_t i = 0; i < work.size(); i++)
        {
            // Too large to answer: the release stays as it is today.
            if (work.size() > 20000) return false;
            const llvm::Value* node = work[i].Value;
            const unsigned level = work[i].Level;
            if (level == 0 && walk.Deleted.contains(node)) deleted = true;
            for (const llvm::Use& edge : node->uses())
            {
                const llvm::User* use = edge.getUser();
                if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                {
                    if (level > 0 && !walk.GatedCleanups.contains(read)
                        && (level > 1 || read->getType()->isPointerTy())) push(read, level - 1);
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    if (store->getValueOperand() != node)
                    {
                        // A closure's `move` nulls its capture: the enclosing local never sees that.
                        if (level == 1 && !llvm::isa<llvm::AllocaInst>(AddressedObject(node))
                            && !(ofCapture && llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand()))) return false;
                        continue;
                    }
                    const llvm::Value* object = AddressedObject(store->getPointerOperand());
                    const llvm::Value* env = nullptr;
                    unsigned field = 0;
                    if (llvm::isa<llvm::AllocaInst>(object)) push(object, level + 1);
                    else if (level == 0)
                        if (const auto* body = CapturingClosure(store->getPointerOperand(), env, field))
                            deleted |= ClosureMayDeleteCapture(walk, body, field);
                }
                else if (llvm::isa<llvm::GetElementPtrInst>(use))
                {
                    const auto* step = llvm::cast<llvm::GetElementPtrInst>(use);
                    if (level > 0 || step->hasAllZeroIndices()) push(step, level);
                }
                else if (llvm::isa<llvm::SelectInst, llvm::PHINode>(use)) push(use, level);
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr || callee->isIntrinsic() || !call->isArgOperand(&edge)) continue;
                    const unsigned index = call->getArgOperandNo(&edge);
                    if (IsFreeingCallee(callee)) { deleted |= level == 0; continue; }
                    const auto* symbol = FindSymbolForFunction(callee);
                    if (symbol == nullptr || symbol->IsCxx) continue;
                    if (level == 0 && TakesPointerOver(*symbol, callee, index)) { deleted = true; continue; }
                    // Core bodies are only present on a cold cache, so they are never read.
                    if (symbol->IsCoreLibraryFunction || index >= callee->arg_size() || !FunctionBodyIsComplete(callee)) continue;
                    push(callee->getArg(index), level);
                    if (level == 0 && call->getType()->isPointerTy() && !symbol->ReturnsFreshOnly) push(call, 0);
                }
            }
        }
        return deleted;
}

// Whether the callee may store to the place `loads` reads away from the block: another block (or null) is there then.
// One walk over every body on the way, so recursive callees need no special case.
bool LLVMBackend::MayStoreToPlace(BlockWalk& walk, const llvm::Function* callee, unsigned index, unsigned loads, int64_t offset)
{
        auto [known, first] = walk.PlaceStores.try_emplace({ callee, index, loads, offset }, true);
        if (!first) return known->second;
        std::vector<PlaceName> names;
        std::set<std::tuple<const llvm::Value*, unsigned, int64_t>> seen;
        auto push = [&](const llvm::Value* value, unsigned reads, int64_t at) {
            if (seen.insert({ value, reads, at }).second) names.push_back({ value, reads, at });
        };
        // False: the body cannot be read. A core method only writes its own object.
        auto enter = [&](const llvm::Function* target, unsigned passed, unsigned reads, int64_t at) {
            const auto* symbol = target == nullptr ? nullptr : FindSymbolForFunction(target);
            if (symbol != nullptr && symbol->IsCoreLibraryFunction)
            {
                const auto* self = passed != 0 || symbol->Parameters.empty() ? nullptr : FindDataStructure(symbol->Parameters[0].TypeName);
                return at < 0 || (self != nullptr && self->StructType != nullptr && self->StructType->isSized()
                    && static_cast<uint64_t>(at) >= module->getDataLayout().getTypeAllocSize(self->StructType).getFixedValue());
            }
            if (symbol == nullptr || symbol->IsCxx || passed >= target->arg_size() || !FunctionBodyIsComplete(target)) return at < 0;
            push(target->getArg(passed), reads, at);
            return true;
        };
        if (!enter(callee, index, loads, offset)) return true;
        for (size_t i = 0; i < names.size(); i++)
        {
            if (names.size() > 5000) return true;
            const auto [node, reads, at] = names[i];
            for (const llvm::Use& edge : node->uses())
            {
                const llvm::User* use = edge.getUser();
                if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                {
                    if (reads > 1 && read->getType()->isPointerTy()) push(read, reads - 1, at);
                }
                else if (const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(use))
                {
                    llvm::APInt moved(64, 0);
                    if (reads > 1 || !step->accumulateConstantOffset(module->getDataLayout(), moved)) return true;
                    push(step, 1, at - moved.getSExtValue());
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                    if (store->getValueOperand() != node)
                    {
                        if (slot == nullptr && StoreCoversPlace(store, reads, at)) return true;
                    }
                    else if (slot != nullptr && OnlyStoredValue(slot) == node) push(slot, reads + 1, at);
                    else return true;
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    const llvm::Function* target = call->getCalledFunction();
                    if (const auto* copy = llvm::dyn_cast<llvm::MemIntrinsic>(call))
                    {
                        if (copy->getRawDest() == node && !llvm::isa<llvm::AllocaInst>(node) && at >= 0) return true;
                        continue;
                    }
                    if ((target != nullptr && (target->isIntrinsic() || IsFreeingCallee(target))) || !call->isArgOperand(&edge)) continue;
                    if (!enter(target, call->getArgOperandNo(&edge), reads, at)) return true;
                }
                else if (!llvm::isa<llvm::ICmpInst>(use)) return true;
            }
        }
        return walk.PlaceStores[{ callee, index, loads, offset }] = false;
}

bool LLVMBackend::StoreCoversPlace(const llvm::StoreInst* store, unsigned loads, int64_t offset) const
{
        const auto size = module->getDataLayout().getTypeStoreSize(store->getValueOperand()->getType()).getFixedValue();
        return loads > 1 || (loads == 1 && offset >= 0 && static_cast<uint64_t>(offset) < size);
}

// The places in one body that free the block, and those that null the pointer to it. False: another block may be put there.
bool LLVMBackend::CollectFreeSites(BlockWalk& walk, std::vector<PlaceName> names, FreeSites& sites)
{
        // A value read and freed in one block counts from the read: passing it on by `move` nulls the place in between.
        auto freed = [&](const llvm::Instruction* at, const llvm::Value* pointer) {
            const auto* read = llvm::dyn_cast<llvm::LoadInst>(pointer);
            if (read != nullptr && read->getParent() == at->getParent() && read->comesBefore(at)) at = read;
            auto [it, first] = sites.Frees.try_emplace(at->getParent(), at);
            if (!first && at->comesBefore(it->second)) it->second = at;
        };
        for (size_t i = 0; i < names.size(); i++)
        {
            if (names.size() > 1000) return false;
            const auto [node, loads, at] = names[i];
            if (loads == 0 && walk.Deleted.contains(node))
                if (const auto* inst = llvm::dyn_cast<llvm::Instruction>(node)) freed(inst, node);
            const bool byAddress = loads > 0 && !llvm::isa<llvm::AllocaInst>(node);
            for (const llvm::Use& edge : node->uses())
            {
                const llvm::User* use = edge.getUser();
                if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                {
                    // Through a local first: the offset is into what the last pointer names.
                    if (loads > 1 && read->getType()->isPointerTy()) names.push_back({ read, loads - 1, at });
                    else if (loads == 1 && at == 0 && read->getType()->isPointerTy()) names.push_back({ read, 0, 0 });
                }
                else if (const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(use))
                {
                    llvm::APInt moved(64, 0);
                    // A place that cannot be told from its neighbours may be written through this address.
                    if (byAddress && (loads > 1 || !step->accumulateConstantOffset(module->getDataLayout(), moved))) return false;
                    moved = 0;
                    if (loads == 1 && step->getPointerOperand() == node && !llvm::isa<llvm::AllocaInst>(node)
                        && step->accumulateConstantOffset(module->getDataLayout(), moved))
                        names.push_back({ step, 1, at - moved.getSExtValue() });
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    if (store->getValueOperand() != node)
                    {
                        // `*p = other`: the caller's pointer names another block afterwards.
                        if (llvm::isa<llvm::AllocaInst>(node) || !StoreCoversPlace(store, loads, at)) continue;
                        if (loads != 1 || at != 0 || !llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) return false;
                        sites.Cleared.push_back(store);
                        continue;
                    }
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                    if (slot != nullptr && OnlyStoredValue(slot) == node) names.push_back({ slot, loads + 1, at });
                    else if (loads > 0) return false;
                }
                else if (const auto* test = llvm::dyn_cast<llvm::ICmpInst>(use))
                {
                    if (!test->isEquality() || !llvm::isa<llvm::ConstantPointerNull>(test->getOperand(1))) continue;
                    for (const llvm::User* reader : test->users())
                        if (const auto* branch = llvm::dyn_cast<llvm::BranchInst>(reader); branch != nullptr && branch->isConditional())
                            sites.NullEdges.insert({ branch->getParent(),
                                branch->getSuccessor(test->getPredicate() == llvm::ICmpInst::ICMP_EQ ? 0 : 1) });
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    const llvm::Function* target = call->getCalledFunction();
                    if (const auto* copy = llvm::dyn_cast<llvm::MemIntrinsic>(call); copy != nullptr && byAddress
                        && copy->getRawDest() == node && at >= 0) return false;
                    if ((target != nullptr && target->isIntrinsic()) || !call->isArgOperand(&edge)) continue;
                    if (target == nullptr)
                    {
                        if (byAddress && at >= 0) return false;
                        continue;
                    }
                    const unsigned passed = call->getArgOperandNo(&edge);
                    if (loads == 0 && IsFreeingCallee(target)) { freed(call, node); continue; }
                    if (IsFreeingCallee(target)) continue;
                    if (CalleeFreesBlock(walk, target, passed, loads, at)) freed(call, node);
                    else if (byAddress && MayStoreToPlace(walk, target, passed, loads, at)) return false;
                    std::set<unsigned> returned;
                    if (loads == 0 && call->getType()->isPointerTy() && ReturnsOnlyItsArguments(target, returned, 0)
                        && returned == std::set<unsigned>{ passed }) names.push_back({ call, 0, 0 });
                }
                else if (loads > 0 && !llvm::isa<llvm::ReturnInst>(use)) return false;
            }
        }
        return true;
}

// No path nulls the pointer while the block still lives, and with `always` none returns without freeing it.
bool LLVMBackend::FreedBeforeCleared(const llvm::Function* body, const FreeSites& sites, bool always)
{
        std::vector<const llvm::BasicBlock*> work{ &body->getEntryBlock() };
        std::unordered_set<const llvm::BasicBlock*> seen{ work[0] };
        for (size_t i = 0; i < work.size(); i++)
        {
            auto free = sites.Frees.find(work[i]);
            for (const llvm::Instruction* cleared : sites.Cleared)
                if (cleared->getParent() == work[i] && (free == sites.Frees.end() || cleared->comesBefore(free->second))) return false;
            if (free != sites.Frees.end()) continue;
            if (always && llvm::isa<llvm::ReturnInst>(work[i]->getTerminator())) return false;
            for (const llvm::BasicBlock* next : llvm::successors(work[i]))
                if (!sites.NullEdges.contains({ work[i], next }) && seen.insert(next).second) work.push_back(next);
        }
        return true;
}

bool LLVMBackend::CalleeFreesBlock(BlockWalk& walk, const llvm::Function* callee, unsigned index, unsigned level, int64_t offset)
{
        const auto* symbol = FindSymbolForFunction(callee);
        if (symbol == nullptr || symbol->IsCxx) return false;
        if (level == 0 && TakesPointerOver(*symbol, callee, index)) return true;
        if (symbol->IsCoreLibraryFunction || index >= callee->arg_size() || !FunctionBodyIsComplete(callee)) return false;
        auto [known, first] = walk.CalleeDeletes.try_emplace({ callee, index, level, offset }, false);
        if (!first) return known->second;
        FreeSites sites;
        if (!CollectFreeSites(walk, { { callee->getArg(index), level, offset } }, sites) || sites.Frees.empty()
            || !FreedBeforeCleared(callee, sites, true)) return false;
        return walk.CalleeDeletes[{ callee, index, level, offset }] = true;
}

bool LLVMBackend::ClosureMayDeleteCapture(BlockWalk& walk, const llvm::Function* body, unsigned field)
{
        if (body->arg_size() == 0 || !FunctionBodyIsComplete(body)) return false;
        auto [it, first] = walk.ClosureDeletes.try_emplace({ body, field }, false);
        if (!first) return it->second;
        std::vector<BlockRef> captures;
        std::vector<const llvm::Value*> envs{ body->getArg(body->arg_size() - 1) };
        for (size_t i = 0; i < envs.size(); i++)
            for (const llvm::User* use : envs[i]->users())
            {
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    if (i != 0 || !llvm::isa<llvm::AllocaInst>(store->getPointerOperand())) continue;
                    for (const llvm::User* read : store->getPointerOperand()->users())
                        if (llvm::isa<llvm::LoadInst>(read)) envs.push_back(read);
                    continue;
                }
                const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(use);
                if (step == nullptr || step->getNumIndices() != 2) continue;
                const auto* member = llvm::dyn_cast<llvm::ConstantInt>(step->getOperand(2));
                if (member != nullptr && member->getZExtValue() == field) captures.push_back({ step, 1 });
            }
        // The caller reads a null capture as a freed one, so nothing else may null it.
        std::vector<PlaceName> places;
        for (const auto& capture : captures) places.push_back({ capture.Value, 1, 0 });
        FreeSites sites;
        const bool deletes = WalkMayDeleteBlock(walk, std::move(captures), true)
            && CollectFreeSites(walk, std::move(places), sites) && FreedBeforeCleared(body, sites, false);
        walk.ClosureDeletes[{ body, field }] = deletes;
        return deletes;
}

// The pointer reads through the same struct field as `address`, anywhere in the function.
const std::vector<const llvm::LoadInst*>* LLVMBackend::ReadsOfField(BlockWalk& walk, const llvm::Function* fn, const llvm::Value* address)
{
        auto key = [](const llvm::Value* at) -> BlockWalk::FieldKey {
            const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(at);
            if (step == nullptr) return { nullptr, nullptr };
            const llvm::Value* index = step->getOperand(step->getNumOperands() - 1);
            return { step->getSourceElementType(), llvm::isa<llvm::Constant>(index) ? index : nullptr };
        };
        auto [it, first] = walk.FieldReads.try_emplace(fn);
        if (first)
            for (const auto& block : *fn)
                for (const auto& inst : block)
                    if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(&inst); read != nullptr && read->getType()->isPointerTy())
                        if (auto field = key(read->getPointerOperand()); field.first != nullptr) it->second[field].push_back(read);
        auto found = it->second.find(key(address));
        return found == it->second.end() ? nullptr : &found->second;
}

// Every pointer capture of a closure body: freeing its block in there nulls it, and the caller of the closure sees that.
void LLVMBackend::CaptureSlotOwners(std::vector<RawOwnerSlot>& owners)
{
        for (llvm::Function& body : *module)
        {
            if (body.isDeclaration() || !body.getName().starts_with("___lambda_")) continue;
            for (llvm::Instruction& inst : body.getEntryBlock())
                if (auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst); step != nullptr
                    && step->hasMetadata(kCaptureSlotMD) && step->getResultElementType()->isPointerTy())
                    owners.push_back({ step, nullptr, 0, true });
        }
}

// The byte offsets from `address` at which a pointer is stored into the local `object`.
std::set<int64_t> LLVMBackend::PointersStoredInto(const llvm::AllocaInst* object, const llvm::Value* address) const
{
        const llvm::DataLayout& layout = module->getDataLayout();
        llvm::APInt start(64, 0);
        std::set<int64_t> stores;
        if (address->stripAndAccumulateConstantOffsets(layout, start, true) != object) return stores;
        std::vector<std::pair<const llvm::Value*, int64_t>> work{ { object, 0 } };
        for (size_t i = 0; i < work.size() && i < 1000; i++)
            for (const llvm::User* use : work[i].first->users())
            {
                const auto [node, at] = work[i];
                llvm::APInt moved(64, 0);
                if (const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(use);
                    step != nullptr && step->getPointerOperand() == node && step->accumulateConstantOffset(layout, moved))
                    work.push_back({ step, at + moved.getSExtValue() });
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                         store != nullptr && store->getPointerOperand() == node && store->getValueOperand()->getType()->isPointerTy())
                    stores.insert(at - start.getSExtValue());
            }
        return stores;
}

// The type of the pointer an owning local holds: a `unique` local is a struct around its one pointer.
llvm::Type* LLVMBackend::RawOwnerPointerType(const RawOwnerSlot& owner)
{
        const llvm::Value* slot = owner.Slot;
        llvm::Type* type = owner.Capture ? llvm::cast<llvm::GetElementPtrInst>(slot)->getResultElementType()
            : llvm::cast<llvm::AllocaInst>(slot)->getAllocatedType();
        auto* wrapper = llvm::dyn_cast<llvm::StructType>(type);
        if (wrapper != nullptr && owner.Flag == nullptr && !wrapper->isOpaque() && wrapper->getNumElements() > 0)
            type = wrapper->getElementType(0);
        return type->isPointerTy() ? type : nullptr;
}

// The loads of a pointer local each of its stores can reach. Empty when the local is given one block only, has its
// address taken, or is too large to answer: then any load may see any store.
LLVMBackend::BlockWalk::LoadsOfStores LLVMBackend::LoadsReachedByStores(const llvm::AllocaInst* slot)
{
        BlockWalk::LoadsOfStores reached;
        llvm::MapVector<const llvm::BasicBlock*, std::vector<const llvm::Instruction*>> uses;
        size_t given = 0;
        for (const llvm::User* user : slot->users())
        {
            const auto* use = llvm::cast<llvm::Instruction>(user);
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
            if (store != nullptr ? store->getPointerOperand() != slot || store->getValueOperand() == slot
                                 : !llvm::isa<llvm::LoadInst>(use)) return {};
            given += store != nullptr && !llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand());
            uses[use->getParent()].push_back(use);
        }
        if (given < 2) return {};
        for (auto& [block, list] : uses)
        {
            std::ranges::sort(list, [](const llvm::Instruction* a, const llvm::Instruction* b) { return a->comesBefore(b); });
            for (const llvm::Instruction* use : list)
                if (llvm::isa<llvm::StoreInst>(use)) reached.try_emplace(use);
        }
        size_t steps = 0;
        for (const auto& [block, list] : uses)
        {
            const llvm::Instruction* last = nullptr;
            std::vector<const llvm::LoadInst*> exposed;
            for (const llvm::Instruction* use : list)
            {
                const auto* read = llvm::dyn_cast<llvm::LoadInst>(use);
                if (read == nullptr) last = use;
                else if (last != nullptr) reached[last].push_back(read);
                else exposed.push_back(read);
            }
            if (exposed.empty()) continue;
            // Loads ahead of the block's first store read what the nearest stores above left.
            std::vector<const llvm::BasicBlock*> work{ block };
            std::unordered_set<const llvm::BasicBlock*> seen;
            for (size_t i = 0; i < work.size(); i++)
                for (const llvm::BasicBlock* above : llvm::predecessors(work[i]))
                {
                    if (!seen.insert(above).second) continue;
                    if (++steps > 100000) return {};
                    const llvm::Instruction* store = nullptr;
                    if (auto it = uses.find(above); it != uses.end())
                        for (const llvm::Instruction* use : it->second)
                            if (llvm::isa<llvm::StoreInst>(use)) store = use;
                    if (store == nullptr) work.push_back(above);
                    else reached[store].insert(reached[store].end(), exposed.begin(), exposed.end());
                }
        }
        return reached;
}

/*
 * Skips the scope-exit release of one owning local wherever its block is freed through a name no delete site
 * could connect with the local: `head = n; c = head; delete c;`, `x = id(t); delete x;`. The names are followed
 * forward from the local. Each such place compares the pointer with what the local holds when it runs, so freeing
 * another block changes nothing. A block that is only stored or returned keeps the release it has.
 */
void LLVMBackend::FindAliasedReleases(BlockWalk& walk, const RawOwnerSlot& owner)
{
        auto* slot = llvm::dyn_cast_or_null<llvm::Instruction>(owner.Slot);
        auto* flag = llvm::dyn_cast_or_null<llvm::AllocaInst>(owner.Flag);
        if (slot == nullptr || slot->getParent() == nullptr || RawOwnerPointerType(owner) == nullptr) return;
        // A flag no store ever sets owns nothing.
        if (flag != nullptr && std::ranges::none_of(flag->users(), [](const llvm::User* use) {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(use);
                return store != nullptr && UnsetFlagValue(store->getValueOperand(), 4) != 0; })) return;
        std::vector<BlockRef> work;
        llvm::DenseSet<std::pair<const llvm::Value*, unsigned>> seen;
        bool reassignedByAddress = false;
        auto push = [&](BlockRef ref) {
            const unsigned key = ref.Level * 4u + (ref.Named ? 1u : 0u) + (ref.ByAddress ? 2u : 0u);
            if (ref.Level <= 4 && seen.insert({ ref.Value, key }).second) work.push_back(ref);
        };
        std::vector<std::pair<BlockWalk::Sink, bool>> sinks;   // and whether it was reached by the local's address
        std::set<std::pair<const llvm::Value*, std::pair<const llvm::Value*, int64_t>>> placed;
        auto sink = [&](const llvm::Instruction* at, const llvm::Value* pointer, bool byAddress,
                        int argument = -1, int64_t offset = 0, const llvm::Value* root = nullptr) {
            if (pointer != nullptr && !pointer->getType()->isPointerTy()) return;
            if (at != nullptr && placed.insert({ at, { pointer, argument < 0 ? -1 : offset } }).second)
                sinks.push_back({ { &owner, const_cast<llvm::Instruction*>(at), pointer, argument, offset, root }, byAddress });
        };
        // The pointer can be read back from the global or field it was stored to, then freed through that name.
        auto readBack = [&](const llvm::Value* address, BlockRef next) {
            next.Level = 0;
            next.Named = true;
            auto add = [&](const llvm::LoadInst* read) {
                next.Value = read;
                if (!walk.GatedCleanups.contains(read)) push(next);
            };
            if (llvm::isa<llvm::GlobalVariable>(address))
            {
                for (const llvm::User* use : address->users())
                    if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use);
                        read != nullptr && read->getFunction() == slot->getFunction() && read->getType()->isPointerTy()) add(read);
            }
            else if (const auto* reads = ReadsOfField(walk, slot->getFunction(), address))
                for (const llvm::LoadInst* read : *reads) add(read);
        };
        auto after = [](const llvm::Value* value) -> const llvm::Instruction* {
            const auto* made = llvm::dyn_cast<llvm::Instruction>(value);
            if (made == nullptr || made->isTerminator()) return nullptr;
            return llvm::isa<llvm::PHINode>(made) ? &*made->getParent()->getFirstInsertionPt() : made->getNextNode();
        };
        push({ .Value = slot, .Level = 1, .Root = slot });
        for (const llvm::User* use : slot->users())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use); store != nullptr && store->getPointerOperand() == slot
                && llvm::isa<llvm::Instruction>(store->getValueOperand()) && !llvm::isa<llvm::LoadInst>(store->getValueOperand()))
                push({ .Value = store->getValueOperand() });
        for (size_t i = 0; i < work.size() && work.size() < 20000; i++)
        {
            const BlockRef ref = work[i];
            const llvm::Value* node = ref.Value;
            if (ref.Level == 0 && (ref.Named || owner.Capture) && walk.Deleted.contains(node)) sink(after(node), node, ref.ByAddress);
            for (const llvm::Use& edge : node->uses())
            {
                const llvm::User* use = edge.getUser();
                BlockRef next = ref;
                next.Value = use;
                if (const auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                {
                    // The local's own release, delete and `move` name nothing else.
                    if (ref.Level == 0 || walk.GatedCleanups.contains(read)
                        || (node == slot && !owner.Capture && walk.Leaving.contains(read))) continue;
                    llvm::Type* loaded = read->getType();
                    if (!loaded->isPointerTy() && (ref.Level != 1 || !loaded->isAggregateType())) continue;
                    next.Level--;
                    push(next);
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(use))
                {
                    const llvm::Value* address = store->getPointerOperand();
                    if (store->getValueOperand() != node)
                    {
                        reassignedByAddress |= ref.Level == 1 && !llvm::isa<llvm::AllocaInst>(AddressedObject(node))
                            && !llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand());
                        continue;
                    }
                    if (address == slot) continue;
                    const llvm::Value* object = AddressedObject(address);
                    const llvm::Value* env = nullptr;
                    unsigned field = 0;
                    if (const auto* target = llvm::dyn_cast<llvm::AllocaInst>(object))
                    {
                        auto depth = localScopeDepth_.find(target);
                        // The store site answered for a plain copy to an outer local.
                        if (ref.Level == 0 && !ref.Named && depth != localScopeDepth_.end() && depth->second < owner.Depth) continue;
                        next.Value = target;
                        if (next.Level++ == 0) next.Root = target;
                        const bool whole = target == address && target->getAllocatedType()->isPointerTy();
                        next.Named = true;
                        next.ByAddress |= ref.Level > 0;
                        if (whole && ref.Level == 0)
                        {
                            // Only what this store can still be read by: a cursor reused for many blocks names one at a time.
                            auto [reads, first] = walk.Reads.try_emplace(target);
                            if (first) reads->second = LoadsReachedByStores(target);
                            if (auto it = reads->second.find(store); it != reads->second.end())
                            {
                                next.Level = 0;
                                for (const llvm::LoadInst* read : it->second)
                                {
                                    next.Value = read;
                                    if (!walk.GatedCleanups.contains(read)) push(next);
                                }
                                continue;
                            }
                        }
                        push(next);
                    }
                    else if (ref.Level != 0) continue;
                    else if (const auto* body = CapturingClosure(address, env, field))
                    {
                        if (!ClosureMayDeleteCapture(walk, body, field)) continue;
                        ClosureCalls calls;
                        if (!OnlyCalledLocally(env, calls)) continue;
                        // The closure only runs in these calls, and each nulls the capture when it freed the block.
                        for (const auto& [call, passed] : calls)
                            if (placed.insert({ call, { address, -1 } }).second)
                                walk.Sinks.push_back({ .Owner = &owner, .At = const_cast<llvm::CallBase*>(call),
                                    .Env = llvm::cast<llvm::GetElementPtrInst>(address)->getSourceElementType(),
                                    .Field = field, .Body = body, .Passed = passed });
                    }
                    else if (ref.Named && flag != nullptr) readBack(address, next);
                }
                else if (const auto* step = llvm::dyn_cast<llvm::GetElementPtrInst>(use))
                {
                    if (step->getPointerOperand() == node && (ref.Level > 0 || step->hasAllZeroIndices())) push(next);
                }
                else if (llvm::isa<llvm::SelectInst, llvm::PHINode>(use))
                {
                    next.Named = true;
                    push(next);
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(use))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (const auto* copy = llvm::dyn_cast<llvm::MemTransferInst>(call))
                    {
                        if (ref.Level != 1 || copy->getSource()->stripPointerCasts() != node) continue;
                        next.Value = next.Root = llvm::dyn_cast<llvm::AllocaInst>(AddressedObject(copy->getDest()));
                        next.Named = true;
                        if (next.Value != nullptr) push(next);
                        continue;
                    }
                    if (callee == nullptr || callee->isIntrinsic() || !call->isArgOperand(&edge)) continue;
                    const unsigned index = call->getArgOperandNo(&edge);
                    if (IsFreeingCallee(callee))
                    {
                        // `delete x` nulls x itself; only `free(x)` leaves the local holding the block.
                        if (ref.Level == 0 && (ref.Named || owner.Capture || callee->getName() == "free") && !ReleaseNeverRuns(call))
                            sink(call, node, ref.ByAddress);
                        continue;
                    }
                    const auto* wrapper = call->getMetadata("cflat.borrowing-reset") == nullptr ? nullptr
                        : llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0));
                    if (auto depth = localScopeDepth_.find(wrapper); wrapper != nullptr && ref.Level == 0 && index == 1
                        && (depth == localScopeDepth_.end() || depth->second >= owner.Depth)
                        && std::ranges::none_of(wrapper->users(), [](const llvm::User* use) {
                            const auto* end = llvm::dyn_cast<llvm::CallInst>(use);
                            const auto* ended = end == nullptr ? nullptr : end->getCalledFunction();
                            return ended != nullptr && ended->getName().starts_with("_~unique$"); }))
                    {
                        // The `unique` local runs no destructor; only its next reset frees what it holds.
                        for (const llvm::User* other : wrapper->users())
                            if (const auto* reset = llvm::dyn_cast<llvm::CallInst>(other);
                                reset != nullptr && reset->getArgOperand(0) == wrapper && reset->arg_size() == call->arg_size()
                                && reset->getCalledFunction() == callee)
                                sink(reset, nullptr, ref.ByAddress, 0, 0, wrapper);
                        continue;
                    }
                    // A callee that only may free it changes nothing: the caller cannot tell whether it did.
                    if (ref.Level == 0 && CalleeFreesBlock(walk, callee, index, 0))
                    {
                        // Passing the local itself to a `move` parameter nulls it at the call site already.
                        if (ref.Named || !TakesPointerOver(*FindSymbolForFunction(callee), callee, index))
                            sink(call, node, ref.ByAddress);
                    }
                    // A callee given a flagless owner's own address (its destructor too) frees what it finds there.
                    else if (ref.Level == 1 && (flag != nullptr || node != slot))
                    {
                        std::set<int64_t> offsets{ 0 };
                        const auto* object = llvm::dyn_cast<llvm::AllocaInst>(AddressedObject(node));
                        if (object != nullptr && !object->getAllocatedType()->isPointerTy()) offsets = PointersStoredInto(object, node);
                        for (const int64_t offset : offsets)
                            if (CalleeFreesBlock(walk, callee, index, 1, offset))
                                sink(call, nullptr, node != slot && ref.ByAddress, static_cast<int>(index), offset, ref.Root);
                    }
                    if (!call->getType()->isPointerTy()) continue;
                    if (ref.Level == 1 && node == slot && call->getMetadata("cflat.core-unique.raw-read") != nullptr)
                    {
                        next.Level = 0;
                        push(next);
                        continue;
                    }
                    if (ref.Level != 0) continue;
                    // The result may be the argument, unless the callee only returns fresh blocks.
                    const auto* symbol = FindSymbolForFunction(callee);
                    if (symbol != nullptr && symbol->ReturnsFreshOnly) continue;
                    next.Named = true;
                    push(next);
                }
            }
        }
        for (const auto& [found, byAddress] : sinks)
            if (!byAddress || !reassignedByAddress) walk.Sinks.push_back(found);
}

void LLVMBackend::EmitAliasedRelease(const BlockWalk::Sink& sink)
{
        llvm::Value* slot = sink.Owner->Slot;
        llvm::Value* flag = sink.Owner->Flag;
        llvm::Type* pointerType = RawOwnerPointerType(*sink.Owner);
        auto give = [&](llvm::IRBuilder<>& at, llvm::Value* taken, llvm::Value* held) {
            if (flag == nullptr)
            {
                at.CreateStore(at.CreateSelect(taken, llvm::Constant::getNullValue(pointerType), held), slot);
                return;
            }
            auto* own = at.CreateAnd(at.CreateLoad(at.getInt1Ty(), flag, "alias.own"), at.CreateNot(taken));
            at.CreateStore(own, flag);
            if (auto it = rawOwnerEscapeCounts_.find(slot); it != rawOwnerEscapeCounts_.end() && it->second != nullptr)
            {
                llvm::Value* count = it->second;
                at.CreateStore(at.CreateSelect(taken, at.getInt32(kBorrowedEscapeCount),
                                               at.CreateLoad(at.getInt32Ty(), count)), count);
            }
        };
        llvm::IRBuilder<> at(sink.At);
        if (sink.Body != nullptr)
        {
            // The capture held the block before the call and is null after it. The closure called may be another one.
            auto* call = llvm::cast<llvm::CallBase>(sink.At);
            llvm::Value* code = call->getCalledOperand();
            llvm::Value* env = call->getArgOperand(call->arg_size() - 1);
            if (sink.Passed >= 0)
            {
                llvm::Value* fat = call->getArgOperand(static_cast<unsigned>(sink.Passed));
                code = at.CreateExtractValue(fat, { 0u });
                env = at.CreateIntToPtr(at.CreateAnd(at.CreatePtrToInt(at.CreateExtractValue(fat, { 1u }), at.getInt64Ty()),
                                                     at.getInt64(~1ull)), at.getPtrTy());
            }
            auto* same = at.CreateICmpEQ(code, const_cast<llvm::Function*>(sink.Body), "capture.same");
            // Another closure called here is not read: a null slot stands in for the capture.
            llvm::BasicBlock& entry = call->getFunction()->getEntryBlock();
            llvm::IRBuilder<> top(&entry, entry.begin());
            auto* none = top.CreateAlloca(pointerType, nullptr, "capture.none");
            top.SetInsertPoint(&entry, entry.getFirstNonPHIOrDbgOrAlloca());
            top.CreateStore(llvm::Constant::getNullValue(pointerType), none);
            auto* capture = at.CreateSelect(same, at.CreateStructGEP(sink.Env, env, sink.Field), none, "capture.at");
            auto* before = at.CreateLoad(pointerType, capture, "capture.before");
            auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(call);
            if (invoke != nullptr) at.SetInsertPoint(&*invoke->getNormalDest()->getFirstInsertionPt());
            else at.SetInsertPoint(call->getNextNode());
            auto* held = at.CreateLoad(pointerType, slot, "alias.held");
            auto* taken = at.CreateAnd(at.CreateAnd(at.CreateICmpEQ(before, held), at.CreateIsNotNull(before)),
                                       at.CreateIsNull(at.CreateLoad(pointerType, capture, "capture.after")), "alias.taken");
            give(at, taken, held);
            return;
        }
        auto* held = at.CreateLoad(pointerType, slot, "alias.held");
        llvm::Value* pointer = const_cast<llvm::Value*>(sink.Pointer);
        if (sink.Argument >= 0)
        {
            // Only the frame's own memory is read: an argument that points anywhere else (or is null) is another block.
            llvm::Value* object = llvm::cast<llvm::CallBase>(sink.At)->getArgOperand(static_cast<unsigned>(sink.Argument));
            const auto* root = llvm::dyn_cast<llvm::AllocaInst>(sink.Root);
            if (AddressedObject(object) != sink.Root)
            {
                const auto size = root == nullptr ? 0 : root->getAllocationSize(module->getDataLayout())->getFixedValue();
                if (root != nullptr && sink.Offset + module->getDataLayout().getPointerSize() > size) return;
                auto* same = at.CreateICmpEQ(object, const_cast<llvm::Value*>(sink.Root), "alias.same");
                object = const_cast<llvm::Value*>(sink.Root);
                pointer = at.CreateLoad(pointerType, at.CreateConstGEP1_64(at.getInt8Ty(), object, static_cast<uint64_t>(sink.Offset)), "field.held");
                give(at, at.CreateAnd(same, at.CreateICmpEQ(pointer, held), "alias.taken"), held);
                return;
            }
            pointer = at.CreateLoad(pointerType, at.CreateConstGEP1_64(at.getInt8Ty(), object, static_cast<uint64_t>(sink.Offset)), "field.held");
        }
        give(at, pointer != nullptr ? at.CreateICmpEQ(pointer, held, "alias.taken") : at.getTrue(), held);
}

void LLVMBackend::ResolveAliasedReleases()
{
        std::vector<RawOwnerSlot> owners;
        owners.swap(rawOwnerSlots_);
        CaptureSlotOwners(owners);
        if (owners.empty()) return;
        // Every body is lowered: answers given during the walk are asked again.
        holderCalleeVerdicts_.clear();
        holderVerdicts_.clear();
        BlockWalk walk;
        for (const auto& pointer : deletedPointers_)
            if (pointer) walk.Deleted.insert(pointer);
        for (const auto& load : ownSlotLeavingLoads_)
            if (load) walk.Leaving.insert(load);
        for (const auto& load : ownFlagGatedCleanupLoads_)
            if (load) walk.GatedCleanups.insert(load);
        // Nothing is written before every local is answered: the walks read instruction order.
        for (const RawOwnerSlot& owner : owners) FindAliasedReleases(walk, owner);
        for (const BlockWalk::Sink& sink : walk.Sinks) EmitAliasedRelease(sink);
        rawOwnerEscapeCounts_.clear();
}

void LLVMBackend::ResolveChainKeptReleases()
{
        std::vector<ChainKeptRelease> pending;
        pending.swap(chainKeptReleases_);
        // Only a site on a cycle can be reached by a write lowered after it. Any other site is decided once more
        // below, with every use of the holder lowered (a holder that escapes later, see HolderRefEscapes).
        std::unordered_map<const llvm::Function*, std::unordered_set<const llvm::BasicBlock*>> cycles;
        std::vector<ChainKeptRelease> acyclic;
        // Every body is lowered and none changes below, so one answer per holder and field serves all its chains.
        holderCalleeVerdicts_.clear();
        holderVerdicts_.clear();
        std::erase_if(pending, [&](ChainKeptRelease& kept) {
            const auto* site = llvm::dyn_cast_or_null<llvm::Instruction>(kept.Site);
            if (site == nullptr || kept.Target.Destination == nullptr || kept.OwnFlag == nullptr || kept.Slot == nullptr
                || (kept.IsJoin && kept.Joined == nullptr)) return true;
            if (DestructorKeepsField(kept.Target.Destination))
            {
                auto* after = llvm::cast<llvm::Instruction>(kept.Site);
                llvm::IRBuilder<> at(after->getParent(), std::next(after->getIterator()));
                EmitWithheldRelease(at, kept.OwnFlag, kept.Slot, kept.SlotType, kept.Joined);
                return true;
            }
            const llvm::Function* fn = site->getFunction();
            auto [it, first] = cycles.try_emplace(fn);
            if (first)
                for (auto scc = llvm::scc_begin(fn); !scc.isAtEnd(); ++scc)
                    if (scc.hasCycle()) it->second.insert(scc->begin(), scc->end());
            if (it->second.contains(site->getParent())) return false;
            acyclic.push_back(kept);
            return true;
        });
        // A holder that escapes anywhere in the function (its uses are all lowered now) withholds the release.
        for (ChainKeptRelease& kept : acyclic)
        {
            const llvm::Value* destination = kept.Target.Destination;
            llvm::APInt offset(64, 0);
            const llvm::Value* stripped = destination->stripAndAccumulateConstantOffsets(module->getDataLayout(), offset, true);
            // A field or element of a holder, or the holder itself (an array the chain stored into).
            const llvm::Value* base = AddressedObject(destination);
            const int64_t at = stripped == base ? offset.getSExtValue() : -1;
            unsigned level = 1;
            int64_t rootAt = at;
            // `a.next` is one load from the local, `l.head.next` one from a field of it, and so on.
            while (const auto* read = llvm::dyn_cast<llvm::LoadInst>(base))
            {
                base = AddressedObject(read->getPointerOperand());
                level++;
            }
            // An element reached through a call that takes the holder's address (list operator[]).
            if (const auto* into = llvm::dyn_cast<llvm::CallBase>(base))
            {
                for (const llvm::Use& arg : into->args())
                    if (llvm::isa<llvm::AllocaInst>(arg.get())) { base = arg.get(); level = 1; rootAt = -1; break; }
            }
            const auto* holder = llvm::dyn_cast<llvm::AllocaInst>(base);
            if (holder == nullptr) continue;
            if (!SettledHolderEscapes(holder, level, rootAt, at)) continue;
            auto* site = llvm::cast<llvm::Instruction>(kept.Site);
            llvm::IRBuilder<> builderAt(site->getParent(), std::next(site->getIterator()));
            EmitWithheldRelease(builderAt, kept.OwnFlag, kept.Slot, kept.SlotType, kept.Joined);
        }
        // Withholding one block can leave what was stored into it without an owner: repeat until nothing changes.
        for (bool changed = true; changed;)
        {
            changed = false;
            std::erase_if(pending, [&](ChainKeptRelease& kept) {
                auto* site = llvm::cast<llvm::Instruction>(kept.Site);
                if (kept.OwnerDepth <= ChainDestinationDepth(kept.Target.Destination, kept.Target.Bindings, site, true)
                    || kept.OwnerDepth <= ChainDestinationDepth(kept.Target.Destination, kept.Target.Bindings, site)) return false;
                llvm::IRBuilder<> at(site->getParent(), std::next(site->getIterator()));
                EmitWithheldRelease(at, kept.OwnFlag, kept.Slot, kept.SlotType, kept.Joined);
                changed = true;
                return true;
            });
        }
}

bool LLVMBackend::IsRawNewResult(const llvm::Value* value)
{
        const auto* call = llvm::dyn_cast<llvm::CallBase>(value->stripPointerCasts());
        const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
        return callee != nullptr && (callee->getName().starts_with("_operator new$")
            || callee->getName().starts_with("__cflat_opnew_"));
}

void LLVMBackend::SetVariableOwnsProducedInterfaceBox(const std::string& varName, bool value)
{
        if (varName.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(varName))
                { (*it).OwnsProducedInterfaceBox = value; return; }
            if (auto* it = frame.FindVisibleArgument(varName))
                { (*it).OwnsProducedInterfaceBox = value; return; }
        }
    }

void LLVMBackend::SetVariableOwnsInterfaceBox(const std::string& varName, bool value)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).OwnsInterfaceBox = value;
                return;
            }
        }
    }

void LLVMBackend::SetVariableAdoptedInterfaceBox(const std::string& varName, bool value)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(varName);
            if (it != nullptr)
            {
                (*it).AdoptedInterfaceBox = value;
                return;
            }
        }
    }

bool LLVMBackend::IsVariableOwning(const std::string& name) const
{
        if (name.empty()) return false;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return (*it).IsOwning;
            if (auto* it = frame.FindVisibleArgument(name))
                return (*it).IsOwning;
        }
        return false;
    }

bool LLVMBackend::IsVariableBorrowedOwningValue(const std::string& name) const
{
        if (name.empty()) return false;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return (*it).IsBorrowedOwningValue;
            if (auto* it = frame.FindVisibleArgument(name))
                return (*it).IsBorrowedOwningValue;
        }
        return false;
    }

LLVMBackend::VarStorageRef LLVMBackend::FindVariableStorage(const std::string& name) const
{
        if (name.empty()) return {};
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return { (*it).Storage, (*it).BaseType };
            if (auto* it = frame.FindVisibleArgument(name))
                return { (*it).Storage, (*it).BaseType };
        }
        return {};
    }

LLVMBackend::NamedVariable* LLVMBackend::FindLiveNamedVariable(const std::string& name)
{
        if (name.empty()) return nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return &(*it);
            if (auto* it = frame.FindVisibleArgument(name))
                return &(*it);
        }
        return nullptr;
    }

bool LLVMBackend::IsVariableOwningString(const std::string& name) const
{
        if (name.empty()) return false;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return (*it).IsOwningString;
            if (auto* it = frame.FindVisibleArgument(name))
                return (*it).IsOwningString;
        }
        return false;
    }

bool LLVMBackend::IsVariableBorrowingOwnedString(const std::string& name) const
{
        if (name.empty()) return false;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                return (*it).BorrowsOwnedString;
            if (auto* it = frame.FindVisibleArgument(name))
                return (*it).BorrowsOwnedString;
        }
        return false;
    }

void LLVMBackend::SetVariableBorrowsOwnedString(const std::string& name, bool value)
{
        if (name.empty()) return;
        auto* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        auto* function = here != nullptr ? here->getParent() : nullptr;
        auto apply = [&](NamedVariable& nv) {
            if (value)
            {
                nv.BorrowsOwnedString = true;
                nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::OwnedStringBorrowBlock, here);
                nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::OwnedStringBorrowFunction, function);
            }
            else if (nv.BorrowsOwnedString
                     && nv.RarePtrs.get().OwnedStringBorrowBlock == here
                     && nv.RarePtrs.get().OwnedStringBorrowFunction == function)
            {
                nv.BorrowsOwnedString = false;
                if (nv.RarePtrs.engaged()) nv.RarePtrs.mut().OwnedStringBorrowBlock = nullptr;
                if (nv.RarePtrs.engaged()) nv.RarePtrs.mut().OwnedStringBorrowFunction = nullptr;
            }
        };
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                { apply((*it)); return; }
            if (auto* it = frame.FindVisibleArgument(name))
                { apply((*it)); return; }
        }
    }

// The event `block` held as the delete in it was emitted: nullopt none, true Borrow, false Kill.
static std::optional<bool> OriginBorrowOf(const LLVMBackend::NamedVariable& nv, const llvm::BasicBlock* block)
{
        if (block == nullptr) return std::nullopt;
        auto event = std::ranges::find(nv.OwnedElementEvents, block, &LLVMBackend::OwnedElementBorrowEvent::Block);
        if (event == nv.OwnedElementEvents.end()) return std::nullopt;
        return event->Borrow;
}

bool LLVMBackend::OwnedElementBorrowReaches(const NamedVariable& nv) const
{
        llvm::BasicBlock* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        return OwnedElementBorrowReachesFrom(nv, here, OriginBorrowOf(nv, here));
}

bool LLVMBackend::OwnedElementBorrowReachesFrom(const NamedVariable& nv, llvm::BasicBlock* from,
        std::optional<bool> originBorrow) const
{
        if (!nv.BorrowsOwnedElement) return false;
        // No insert block, or a fact with no recorded events: keep the may-borrow answer.
        if (from == nullptr || nv.OwnedElementEvents.empty()) return true;
        llvm::Function* function = from->getParent();
        if (std::ranges::any_of(nv.OwnedElementEvents,
                [&](const OwnedElementBorrowEvent& e) { return e.Function != function; }))
            return true;
        // The origin block answers for itself only as it stood at the delete; a later event in it
        // comes after the delete and reaches the delete only through a backedge (read below).
        if (originBorrow.has_value()) return *originBorrow;
        // Backward walk from the origin's predecessors. The first event on a path decides it (Borrow
        // keeps the element live, Kill ends that path). Only predecessor edges are read, so a block
        // still being emitted (no terminator yet) is never touched.
        llvm::SmallPtrSet<const llvm::BasicBlock*, 16> seen;
        llvm::SmallVector<llvm::BasicBlock*, 16> work;
        for (llvm::BasicBlock* pred : llvm::predecessors(from))
            if (seen.insert(pred).second) work.push_back(pred);
        while (!work.empty())
        {
            llvm::BasicBlock* block = work.pop_back_val();
            if (auto event = std::ranges::find(nv.OwnedElementEvents, block, &OwnedElementBorrowEvent::Block);
                event != nv.OwnedElementEvents.end())
            {
                if (event->Borrow) return true;
                continue;
            }
            for (llvm::BasicBlock* pred : llvm::predecessors(block))
                if (seen.insert(pred).second) work.push_back(pred);
        }
        return false;
}

const LLVMBackend::NamedVariable* LLVMBackend::FindLocalNamedVariable(const llvm::Value* storage) const
{
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            for (const auto& [name, nv] : frame.namedVariable)
                if (nv.Storage == storage) return &nv;
            for (const auto& [name, nv] : frame.functionArgument)
                if (nv.Storage == storage) return &nv;
        }
        return nullptr;
}

void LLVMBackend::DeferOwnedElementDelete(const NamedVariable& operand, int line, int column)
{
        // The live frame variable carries the events; the operand is a copy taken at parse time.
        auto* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        const NamedVariable* live = FindLocalNamedVariable(operand.Storage);
        if (here == nullptr || live == nullptr) return;
        // A block that already held an event answers the walk on its own; that answer cannot change
        // at a later backedge, so there is nothing to re-check.
        const auto origin = OriginBorrowOf(*live, here);
        if (origin.has_value()) return;
        deferredOwnedElementDeletes_[here->getParent()].push_back(
            { operand.Storage, here, origin, line, column });
}

size_t LLVMBackend::BeginDeferredLoop()
{
        auto* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        llvm::Function* function = here != nullptr ? here->getParent() : nullptr;
        size_t mark = 0;
        if (function != nullptr)
        {
                auto found = deferredOwnedElementDeletes_.find(function);
                if (found != deferredOwnedElementDeletes_.end()) mark = found->second.size();
        }
        openDeferredLoops_.emplace_back(function, mark);
        return mark;
}

// Normal loop exit. The loop is popped before the re-check, so a throw from it leaves no open entry.
void LLVMBackend::EndDeferredLoop(size_t mark)
{
        if (openDeferredLoops_.empty()) return;
        llvm::Function* function = openDeferredLoops_.back().first;
        openDeferredLoops_.pop_back();
        // BORSINK: an outermost loop closed, so the sinks held for it can be decided.
        if (std::ranges::none_of(openDeferredLoops_, [&](const auto& open) { return open.first == function; }))
        {
            std::ranges::move(loopBorrowSinks_, std::back_inserter(pendingProvenBorrowSinks_));
            loopBorrowSinks_.clear();
        }
        if (function == nullptr) return;
        RecheckDeferredOwnedElementDeletes(function, mark);
        // The outermost loop of this function: no backedge can reach its records any more.
        if (std::ranges::none_of(openDeferredLoops_, [&](const auto& open) { return open.first == function; }))
            deferredOwnedElementDeletes_.erase(function);
}

// Unwinding exit (LogError may throw): pops only, never checks.
void LLVMBackend::AbandonDeferredLoop() noexcept
{
        if (!openDeferredLoops_.empty()) openDeferredLoops_.pop_back();
}

void LLVMBackend::RecheckDeferredOwnedElementDeletes(llvm::Function* function, size_t from)
{
        auto found = deferredOwnedElementDeletes_.find(function);
        if (found == deferredOwnedElementDeletes_.end() || from >= found->second.size()) return;
        auto& records = found->second;
        // The diagnostic moves the location; restore the caller's on every exit, including a throw.
        struct LocationRestore
        {
                LLVMBackend* self; size_t line; size_t column;
                ~LocationRestore() { self->currentLine = line; self->currentColumn = column; }
        } restore{ this, currentLine, currentColumn };
        for (size_t i = from; i < records.size();)
        {
            const DeferredOwnedElementDelete record = records[i];
            const NamedVariable* nv = FindLocalNamedVariable(record.Storage);
            // Out of scope: the local is re-declared on every later pass, so no backedge reaches it.
            if (nv == nullptr) { records.erase(records.begin() + i); continue; }
            if (!OwnedElementBorrowReachesFrom(*nv, record.Block, record.OriginBorrow)) { ++i; continue; }
            records.erase(records.begin() + i);
            currentLine = record.Line;
            currentColumn = record.Column;
            LogError(OwnedElementDeleteMessage(*nv));
            return;
        }
}

std::string LLVMBackend::OwnedElementDeleteMessage(const NamedVariable& nv) const
{
        std::string name = nv.CallerName.empty() ? nv.TypeAndValue.VariableName : nv.CallerName.get();
        std::string owner = nv.RareFields.get().OwnedElementContainer.empty()
            ? "its container" : "'" + nv.RareFields.get().OwnedElementContainer + "'";
        if (nv.BorrowedElementExternallyOwned)
        {
                // Container-agnostic: any 'alias'-element container (list<alias T*>,
                // queue<alias T*>, ...) hands back pure borrows owned elsewhere.
                return std::format(
                    "cannot delete '{}' - {} declares its elements 'alias' (a pure borrow owned "
                    "elsewhere), so deleting this double-frees when the real owner releases it. Do "
                    "not delete a borrow, or use a 'unique'-element container if it should own them.",
                    name, owner);
        }
        return std::format(
            "cannot delete '{}' - it borrows an element that {} owns, whose "
            "destructor already frees it, so this is a double-free. Remove and free through "
            "the owner instead (e.g. the container's removeAt/erase), or do not delete a borrow.",
            name, owner);
}

void LLVMBackend::SetVariableBorrowsOwnedElement(const std::string& name, bool value,
        const std::string& container, bool externallyOwned)
{
        if (name.empty()) return;
        auto* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        auto* function = here != nullptr ? here->getParent() : nullptr;
        // This block's event: a later event of the same block replaces the earlier one.
        auto record = [&](NamedVariable& nv, bool borrow) {
            auto& events = nv.OwnedElementEvents;
            if (auto event = std::ranges::find(events, here, &OwnedElementBorrowEvent::Block);
                event != events.end())
                event->Borrow = borrow;
            else
                events.push_back({ here, function, borrow });
        };
        auto apply = [&](NamedVariable& nv) {
            if (value)
            {
                record(nv, true);
                nv.BorrowsOwnedElement = true;
                if (!container.empty() || nv.RareFields.engaged())
                    nv.RareFields.mut().OwnedElementContainer = container;
                nv.BorrowedElementExternallyOwned = externallyOwned;
                return;
            }
            // A non-element overwrite matters only while a Borrow event exists.
            if (!nv.BorrowsOwnedElement || nv.OwnedElementEvents.empty()) return;
            record(nv, false);
            ClearOwnedElementFactWithoutBorrow(nv);
        };
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto* it = frame.FindVisibleLocal(name))
                { apply((*it)); return; }
            if (auto* it = frame.FindVisibleArgument(name))
                { apply((*it)); return; }
        }
    }

void LLVMBackend::EmitConditionalOwningPtrCleanup(const NamedVariable& namedVar, llvm::Value* refCount)
{
        auto* zeroCond = builder->CreateICmpEQ(refCount, builder->getInt32(0), "refiszero");
        auto* freeBB = llvm::BasicBlock::Create(*context, "refcount.free", builder->GetInsertBlock()->getParent());
        auto* skipBB = llvm::BasicBlock::Create(*context, "refcount.skip", builder->GetInsertBlock()->getParent());
        builder->CreateCondBr(zeroCond, freeBB, skipBB);
        builder->SetInsertPoint(freeBB);
        EmitOwningPtrCleanup(namedVar);
        builder->CreateBr(skipBB);
        builder->SetInsertPoint(skipBB);
    }

void LLVMBackend::EmitOwningPtrDestructor(const NamedVariable& namedVar, llvm::Value* ptrVal,
                                          const std::string& typeName,
                                          llvm::Value* rawArrayCount)
{
        // TypeName names the C++ pointee even when this allocation is an array of pointers.
        // Pointer elements have no C++ object destructor; only release the backing allocation.
        if (namedVar.TypeAndValue.ValuePointerDepth() >= 2) return;
        auto* dtor = GetFullDestructorForDelete(typeName);
        if (dtor == nullptr) return;

        llvm::Value* count = rawArrayCount;
        if (count == nullptr
            && (namedVar.RawArrayLengthStorage != nullptr || namedVar.RarePtrs.get().RawArrayLength != nullptr))
            count = LoadRawArrayLength(namedVar);
        if (count != nullptr)
        {
            count = Upconvert(count, builder->getInt64Ty());
            auto* arrayBB = llvm::BasicBlock::Create(
                *context, "raw_array_dtor_array", builder->GetInsertBlock()->getParent());
            auto* scalarBB = llvm::BasicBlock::Create(
                *context, "raw_array_dtor_scalar", builder->GetInsertBlock()->getParent());
            auto* doneBB = llvm::BasicBlock::Create(
                *context, "raw_array_dtor_done", builder->GetInsertBlock()->getParent());
            builder->CreateCondBr(
                builder->CreateICmpSGE(count, builder->getInt64(0)), arrayBB, scalarBB);
            builder->SetInsertPoint(arrayBB);
            EmitCountedArrayDestruction(ptrVal, typeName, count);
            builder->CreateBr(doneBB);
            builder->SetInsertPoint(scalarBB);
            builder->CreateCall(dtor->getFunctionType(), dtor, { ptrVal });
            builder->CreateBr(doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        builder->CreateCall(dtor->getFunctionType(), dtor, { ptrVal });
    }

void LLVMBackend::EmitOwningPtrCleanup(const NamedVariable& namedVar, llvm::Value* replacement,
                                       llvm::Value* releaseGate, bool skipElementDestructor)
{
        // Load the current pointer value from the alloca
        auto* ptrVal = builder->CreateLoad(namedVar.BaseType, namedVar.Storage);
        NoteOwnSlotLeavingLoad(ptrVal);
        if (std::exchange(markScopeRelease_, false))
            ptrVal->setMetadata(kScopeReleaseMetadata, llvm::MDNode::get(*context, {}));
        if (namedVar.OwnFlagActive && namedVar.OwnFlag != nullptr
            && namedVar.OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            ownFlagGatedCleanupLoads_.emplace_back(ptrVal);

        // Skip if null (pointer may have been moved out)
        llvm::Value* skipCleanup = builder->CreateICmpEQ(
            ptrVal,
            llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(namedVar.BaseType)));
        if (replacement != nullptr && replacement->getType() == ptrVal->getType())
            skipCleanup = builder->CreateOr(
                skipCleanup, builder->CreateICmpEQ(ptrVal, replacement, "move.same"));
        if (namedVar.OwnFlagActive && namedVar.OwnFlag != nullptr
            && namedVar.OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            skipCleanup = builder->CreateOr(skipCleanup, builder->CreateNot(builder->CreateLoad(
                builder->getInt1Ty(), namedVar.OwnFlag, "own.flag")));
        if (releaseGate != nullptr)
            skipCleanup = builder->CreateOr(skipCleanup, builder->CreateNot(releaseGate));
        auto* cleanupBB = llvm::BasicBlock::Create(*context, "move.cleanup", builder->GetInsertBlock()->getParent());
        auto* afterBB   = llvm::BasicBlock::Create(*context, "move.after",   builder->GetInsertBlock()->getParent());
        builder->CreateCondBr(skipCleanup, afterBB, cleanupBB);

        builder->SetInsertPoint(cleanupBB);

        // M6 - a foreign C++ pointee with a VIRTUAL destructor is released through the vtable's
        // DELETING destructor, which destroys the derived object and frees its storage in one
        // call. This is the scope-exit leg of the explicit `delete` path and must agree with it.
        // A C++ class `new T[n]` block (a view, or a constant raw array count) is an array: never
        // the deleting destructor of element 0.
        const std::string& ownTypeName = namedVar.TypeAndValue.TypeName;
        const bool cxxAllocator = namedVar.TypeAndValue.ValuePointerDepth() < 2
            && CxxClassUsesCxxAllocator(ownTypeName);
        llvm::Value* cxxArrayCount = nullptr;
        if (cxxAllocator
            && (namedVar.RawArrayLengthStorage != nullptr || namedVar.RarePtrs.get().RawArrayLength != nullptr))
            cxxArrayCount = LoadRawArrayLength(namedVar);
        auto* constCount = llvm::dyn_cast_or_null<llvm::ConstantInt>(cxxArrayCount);
        const bool knownCxxArray = cxxAllocator && (namedVar.TypeAndValue.IsArrayView
            || (constCount != nullptr && !constCount->isNegative()));
        if (!namedVar.TypeAndValue.ElemPointer && !knownCxxArray
            && CxxHasVirtualDestructor(namedVar.TypeAndValue.TypeName)
            && EmitCxxVirtualDelete(namedVar.TypeAndValue.TypeName, ptrVal))
        {
            builder->CreateBr(afterBB);
            builder->SetInsertPoint(afterBB);
            return;
        }

        // Call the full destructor (user dtor + member fields) if the type needs one. Resolve
        // through the delete-site resolver: a pointee still incomplete here (self-referential
        // element) binds the deferred stub instead of silently dropping the call.
        if (!skipElementDestructor)
            EmitOwningPtrDestructor(namedVar, ptrVal, namedVar.TypeAndValue.TypeName);

        // Free the pointer. An over-aligned block came from the aligned allocator, so it must be
        // freed via __delete_aligned to match. Two sources: the element TYPE's own alignment
        // (`struct alignas(64) T`), recovered here from the static type just like the `delete`
        // path does, and any per-site `new T[n] alignas(N)` excess carried on the local.
        auto* voidPtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* voidPtr = builder->CreateBitCast(ptrVal, voidPtrTy);
        // The DECLARED clause counts too: a global has no mutable NamedVariable, so its tracked
        // AllocAlignment is never established and only 'alignas(0, N)' on the declaration records
        // that the block came from the aligned allocator.
        uint64_t effAlign = std::max(namedVar.AllocAlignment, namedVar.TypeAndValue.AllocAlignValue);
        if (!namedVar.TypeAndValue.TypeName.empty() && !namedVar.TypeAndValue.ElemPointer)
        {
            TypeAndValue tv{ .TypeName = namedVar.TypeAndValue.TypeName };
            llvm::Type* t = GetType(tv);
            if (t != nullptr && t->isSized())
                effAlign = std::max(effAlign, GetEffectiveAlignmentForType(tv.TypeName, t));
        }
        // A unique owner of a class whose only operator delete is not usual has no suitable delete.
        if (namedVar.TypeAndValue.IsUnique && !namedVar.TypeAndValue.IsArrayView
            && ClassDeleteUnusable(ownTypeName))
            LogError(std::format("cannot release unique '{}': no suitable 'operator delete' - its only "
                "class-scope 'operator delete' is not a usual deallocation function (the second "
                "parameter must be size_t)", SpellType(*this, TypeAndValue{ .TypeName = ownTypeName })));
        // A foreign nontrivial C++ pointee was allocated by the C++ global operator new, so its
        // release must use the matching C++ operator delete - this is the `unique T* p = new T(..)`
        // scope-exit leg, and it has to agree with the explicit `delete p` leg.
        if (cxxAllocator)
        {
            if (namedVar.TypeAndValue.IsArrayView)
                EmitCxxHeapFreeArray(ownTypeName, voidPtr, cxxArrayCount, effAlign);
            else
                EmitCxxHeapFreeCounted(ownTypeName, voidPtr, cxxArrayCount, effAlign);
            builder->CreateBr(afterBB);
            builder->SetInsertPoint(afterBB);
            return;
        }
        llvm::Function* alignedDel = effAlign > kDefaultNewAlign
            ? GetFunction("__delete_aligned") : nullptr;
        if (alignedDel)
            builder->CreateCall(alignedDel->getFunctionType(), alignedDel, { voidPtr });
        else if (auto* opDel = GetFunction("operator delete"))
            builder->CreateCall(opDel->getFunctionType(), opDel, { voidPtr });

        builder->CreateBr(afterBB);
        builder->SetInsertPoint(afterBB);
    }

void LLVMBackend::EmitCountedArrayDestruction(llvm::Value* ptrVal,
                                               const std::string& typeName,
                                               llvm::Value* count, bool countIsUnsigned)
{
        auto* dtor = GetFullDestructorForDelete(typeName);
        auto* ptrTy = llvm::dyn_cast_or_null<llvm::PointerType>(ptrVal ? ptrVal->getType() : nullptr);
        if (dtor == nullptr || ptrTy == nullptr || count == nullptr) return;

        auto* i64Ty = builder->getInt64Ty();
        count = Upconvert(count, i64Ty, countIsUnsigned);
        auto* fn = builder->GetInsertBlock()->getParent();
        auto* condBB = llvm::BasicBlock::Create(*context, "array_dtor_cond", fn);
        auto* bodyBB = llvm::BasicBlock::Create(*context, "array_dtor_body", fn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "array_dtor_done", fn);
        auto* indexAlloca = CreateAlloca(i64Ty);
        builder->CreateStore(count, indexAlloca);
        auto* isNull = builder->CreateICmpEQ(ptrVal, llvm::ConstantPointerNull::get(ptrTy));
        auto* isEmpty = builder->CreateICmpSLE(count, builder->getInt64(0));
        builder->CreateCondBr(builder->CreateOr(isNull, isEmpty), doneBB, condBB);

        builder->SetInsertPoint(condBB);
        auto* index = builder->CreateLoad(i64Ty, indexAlloca);
        builder->CreateCondBr(
            builder->CreateICmpSGT(index, builder->getInt64(0)), bodyBB, doneBB);
        builder->SetInsertPoint(bodyBB);
        auto* next = builder->CreateSub(index, builder->getInt64(1));
        auto* elemType = GetType(TypeAndValue{ .TypeName = typeName });
        auto* elemPtr = builder->CreateGEP(elemType, ptrVal, next, "array_dtor_elem");
        builder->CreateCall(dtor->getFunctionType(), dtor, { elemPtr });
        builder->CreateStore(next, indexAlloca);
        builder->CreateBr(condBB);
        builder->SetInsertPoint(doneBB);
    }

bool LLVMBackend::IsOwningInterfaceValue(const NamedVariable& namedVar) const
{
        return namedVar.IsOwning && namedVar.Storage != nullptr
            && (namedVar.TypeAndValue.IsUnique
                || IsCoreUniqueType(namedVar.TypeAndValue.TypeName)
                || namedVar.OwnsInterfaceBox || namedVar.TypeAndValue.IsMove)
            && namedVar.TypeAndValue.IsFatInterfaceValue();
}

bool LLVMBackend::IsDeclaredMoveInterface(const NamedVariable& namedVar) const
{
        return namedVar.IsOwning && namedVar.Storage != nullptr && namedVar.TypeAndValue.IsMove
            && !namedVar.TypeAndValue.IsUnique && !IsCoreUniqueType(namedVar.TypeAndValue.TypeName)
            && namedVar.TypeAndValue.IsFatInterfaceValue();
}

bool LLVMBackend::InterfaceValueBoxesNonHeapObject(llvm::Value* value, int depth) const
{
        if (value == nullptr || depth > 4) return false;
        if (const auto* record = FindInterfaceBoxByFatValue(value))
        {
            llvm::Value* data = record->DataPointer;
            if (data == nullptr) return false;
            llvm::Value* base = data->stripPointerCasts();
            while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
                base = gep->getPointerOperand()->stripPointerCasts();
            return llvm::isa<llvm::AllocaInst>(base) || llvm::isa<llvm::GlobalVariable>(base);
        }
        // A '?:' join: any arm that boxes a frame or global object is a borrow the sink would free.
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            for (llvm::Value* arm : phi->incoming_values())
                if (InterfaceValueBoxesNonHeapObject(arm, depth + 1)) return true;
            return false;
        }
        // A local: proven only when every store into it boxes a non-heap object (or null).
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        auto* slot = load == nullptr ? nullptr
            : llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
        if (slot == nullptr) return false;
        bool sawBox = false;
        for (llvm::User* user : slot->users())
        {
            if (llvm::isa<llvm::LoadInst>(user)) continue;
            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getPointerOperand() != slot) return false;
            llvm::Value* stored = store->getValueOperand();
            if (auto* constant = llvm::dyn_cast<llvm::Constant>(stored);
                constant != nullptr && constant->isNullValue())
                continue;
            if (!InterfaceValueBoxesNonHeapObject(stored, depth + 1)) return false;
            sawBox = true;
        }
        return sawBox;
}

bool LLVMBackend::InterfaceReturnIsProvablyBorrowed(const llvm::Function* fn) const
{
        if (fn == nullptr || fn->empty()) return false;
        // Follows a value to its root; a local slot counts only when it is a parameter's home.
        auto isBorrowRoot = [](auto&& self, const llvm::Value* value, int depth) -> bool {
            if (value == nullptr || depth > 8) return false;
            value = value->stripPointerCasts();
            if (llvm::isa<llvm::Argument>(value) || llvm::isa<llvm::GlobalVariable>(value)) return true;
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                return self(self, gep->getPointerOperand(), depth + 1);
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            if (load == nullptr) return false;
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot == nullptr) return self(self, load->getPointerOperand(), depth + 1);
            const llvm::Value* only = nullptr;
            for (const llvm::User* user : slot->users())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getPointerOperand() == slot)
                {
                    if (only != nullptr) return false;
                    only = store->getValueOperand();
                }
            return only != nullptr && llvm::isa<llvm::Argument>(only);
        };
        bool sawReturn = false;
        for (const auto& block : *fn)
            for (const auto& inst : block)
            {
                // A body that writes a null interface may hand out what it just took ownership of.
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
                    if (auto* constant = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
                        constant != nullptr && constant->isNullValue()
                        && constant->getType()->isStructTy())
                        return false;
                auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst);
                if (ret == nullptr) continue;
                const llvm::Value* value = ret->getReturnValue();
                if (value == nullptr) return false;
                if (!isBorrowRoot(isBorrowRoot, value, 0)) return false;
                sawReturn = true;
            }
        return sawReturn;
}

bool LLVMBackend::MethodStoresInCoreContainer(const FunctionSymbol& candidate) const
{
        if (!candidate.IsMethod || candidate.Parameters.empty()) return false;
        const auto base = MangledBase(candidate.Parameters[0].TypeName);
        return base == "list" || base == "channel" || base == "spsc_queue";
}

bool LLVMBackend::ResetsUniqueToOwnValue(const FunctionSymbol& candidate, const llvm::Value* receiver,
        const NamedVariable& arg) const
{
        if (!candidate.IsMethod || candidate.Parameters.empty() || receiver == nullptr
            || !IsCoreUniqueType(candidate.Parameters[0].TypeName))
            return false;
        const auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(arg.Primary);
        const FunctionSymbol* getter = call == nullptr || call->getCalledFunction() == nullptr
            ? nullptr : FindSymbolForFunction(call->getCalledFunction());
        return getter != nullptr && getter->IsMethod && !getter->Parameters.empty()
            && getter->Parameters[0].TypeName == candidate.Parameters[0].TypeName && !call->arg_empty()
            && call->getArgOperand(0)->stripPointerCasts() == receiver->stripPointerCasts();
}

llvm::Value* LLVMBackend::PrepareMoveInterfaceArg(const std::string& functionName,
        const TypeAndValue& param, const NamedVariable& arg, llvm::Value* lowered, bool stores)
{
        // A `unique<I>` wrapper hands over through its own transfer.
        if (!arg.TypeAndValue.Pointer && IsCoreUniqueType(arg.TypeAndValue.TypeName))
            return lowered;
        const bool classValue = !arg.TypeAndValue.Pointer && !arg.TypeAndValue.IsInterface;
        if (!classValue)
        {
            if (RejectMoveInterfaceFromBorrow(functionName, param.VariableName, arg, lowered, stores))
                return nullptr;
            // The callee frees this box, however the argument spelled it.
            DisarmDeclaredMoveInterfacesHolding(lowered, nullptr);
            ReleasePlainInterfaceOwnersHolding(lowered, arg.Storage);
            return lowered;
        }
        // A channel stores the box as it did before.
        if (arg.Storage != nullptr && stores) return lowered;
        if (arg.Storage != nullptr && !arg.IsExplicitMove)
        {
            LogNonHeapMoveArgument(functionName, param.VariableName);
            return nullptr;
        }
        llvm::Value* value = arg.Primary;
        if ((value == nullptr || !value->getType()->isStructTy()) && arg.Storage != nullptr
            && arg.BaseType != nullptr)
            value = builder->CreateLoad(arg.BaseType, arg.Storage);
        std::string structName = arg.TypeAndValue.TypeName;
        if (auto* structType = value == nullptr ? nullptr : llvm::dyn_cast<llvm::StructType>(value->getType());
            structName.empty() && structType != nullptr)
            structName = structType->getName().str();
        llvm::Value* heapFat = BoxProducedClassTempOnHeap(value, structName, param.TypeName);
        if (heapFat == nullptr) return lowered;
        // `move s` relocated the value: the source is left zero-filled, as for any move.
        if (arg.Storage != nullptr)
            builder->CreateStore(llvm::Constant::getNullValue(value->getType()), arg.Storage);
        return heapFat;
}

bool LLVMBackend::RejectMoveInterfaceFromBorrow(const std::string& functionName,
        const std::string& paramName, const NamedVariable& arg, llvm::Value* lowered, bool stores)
{
        if (arg.TypeAndValue.Pointer)
        {
            // Boxing a pointer: the pointer itself takes the `move T*` argument checks.
            llvm::Value* pointer = arg.Primary;
            if (pointer == nullptr || !pointer->getType()->isPointerTy()) return false;
            const DeferredText deferredName([&] { return functionName; });
            return RejectMoveParamFromNonHeapAddress(deferredName, paramName, pointer)
                || RejectMoveParamFromBorrowedPointerValue(functionName, paramName, arg, pointer);
        }
        if (!arg.TypeAndValue.IsFatInterfaceValue()) return false;
        if (const NamedVariable* live = FindVariableByStorage(arg.Storage);
            !stores && live != nullptr && !live->RareFields.get().IfaceCopyOfOwner.empty())
        {
            LogOwningLocalCopyMoveSinkError(FindVariableNameByStorage(arg.Storage),
                live->RareFields.get().IfaceCopyOfOwner, paramName, functionName, nullptr);
            return true;
        }
        llvm::Value* source = arg.Primary != nullptr ? arg.Primary : lowered;
        if (InterfaceValueBoxesNonHeapObject(source))
        {
            LogNonHeapMoveArgument(functionName, paramName);
            return true;
        }
        // An `alias` return comes back as a slot the value is then loaded from.
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(source);
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(load != nullptr ? load->getPointerOperand()
                                                                           : source);
        const llvm::Function* fn = call == nullptr ? nullptr : call->getCalledFunction();
        const FunctionSymbol* symbol = fn == nullptr ? nullptr : FindSymbolForFunction(fn);
        if (symbol == nullptr || symbol->IsCxx || symbol->External || symbol->ReturnType.IsMove
            || !symbol->ReturnType.IsFatInterfaceValue() || (load != nullptr && !symbol->ReturnType.IsAlias)
            || DirectCallIsDerivedFromTemp(call, symbol, fn)
            || InterfaceCallPassesOwnedTemp(call, 0))
            return false;
        if (!symbol->ReturnType.IsAlias && !InterfaceReturnIsProvablyBorrowed(fn)) return false;
        LogBorrowedPointerMoveSinkError(std::format("the borrowed result of '{}'",
            DisplayDiagnosticName(symbol->SourceName)), paramName, functionName, "", false);
        return true;
}


// The parameter a returned value reads back through its home slot.
static llvm::Argument* ReturnedParameter(llvm::Value* value)
{
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        if (load == nullptr) return llvm::dyn_cast_or_null<llvm::Argument>(value);
        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
        if (slot == nullptr) return nullptr;
        llvm::Argument* held = nullptr;
        for (llvm::User* user : slot->users())
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                store != nullptr && store->getPointerOperand() == slot
                && (held = llvm::dyn_cast<llvm::Argument>(store->getValueOperand())) == nullptr)
                return nullptr;
        return held;
}

// Clears `flag` when the binding in `slot` holds `data`; a closure environment is opaque.
static void DisarmMoveIfaceIfHolding(llvm::IRBuilderBase& at, llvm::Value* data, llvm::Value* slot,
        llvm::Value* flag, bool closure, llvm::Type* fatType)
{
        llvm::Value* other = closure
            ? at.CreateICmpEQ(data, llvm::Constant::getNullValue(data->getType()))
            : at.CreateICmpNE(data, at.CreateExtractValue(at.CreateLoad(fatType, slot), { 1u }));
        at.CreateStore(at.CreateAnd(at.CreateLoad(at.getInt1Ty(), flag), other), flag);
}

// Every return hands back one parameter, and the call passed an owned temporary there: the
// statement never frees a temp its callee returns, so the sink is the only owner.
bool LLVMBackend::InterfaceCallPassesOwnedTemp(const llvm::CallBase* call, int depth) const
{
        const llvm::Function* fn = call == nullptr ? nullptr : call->getCalledFunction();
        if (fn == nullptr || fn->empty() || depth > 8) return false;
        const llvm::Argument* passed = nullptr;
        for (const llvm::BasicBlock& block : *fn)
            if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator()))
            {
                const llvm::Argument* argument = ReturnedParameter(ret->getReturnValue());
                if (argument == nullptr || (passed != nullptr && passed != argument)) return false;
                passed = argument;
            }
        if (passed == nullptr || passed->getArgNo() >= call->arg_size()) return false;
        llvm::Value* source = call->getArgOperand(passed->getArgNo());
        return IsOwningInterfaceTempValue(source)
            || InterfaceCallPassesOwnedTemp(llvm::dyn_cast<llvm::CallBase>(source), depth + 1);
}

LLVMBackend::NamedVariable* LLVMBackend::FindDeclaredMoveInterfaceBinding(const llvm::Value* slot)
{
        if (slot == nullptr) return nullptr;
        NamedVariable* nv = FindStackArgumentByStorage(slot);
        if (nv == nullptr) nv = FindStackVariableByStorage(slot);
        return nv != nullptr && IsDeclaredMoveInterface(*nv) ? nv : nullptr;
}

void LLVMBackend::ActivateInterfaceOwnFlag(NamedVariable& nv)
{
        if (nv.OwnFlagActive) return;
        ActivateParamOwnFlag(nv);
        if (!nv.OwnFlagActive) return;
        auto* slot = llvm::cast<llvm::AllocaInst>(nv.Storage);
        // Cleanups and the end-of-module pass reach both anywhere: hoist them, slot starting null.
        auto* flag = llvm::cast<llvm::AllocaInst>(nv.OwnFlag);
        auto& entry = slot->getFunction()->getEntryBlock();
        if (slot->getParent() == &entry && flag->getParent() == &entry)
        {
            auto* init = llvm::cast<llvm::StoreInst>(flag->getNextNode());
            init->moveBefore(entry, entry.begin());
            flag->moveBefore(entry, entry.begin());
            slot->moveBefore(entry, entry.begin());
            llvm::IRBuilder<> zero(&entry, std::next(slot->getIterator()));
            zero.CreateStore(llvm::Constant::getNullValue(GetFatPtrType()), slot);
            moveIfaceOwners_.push_back({ llvm::WeakTrackingVH(slot), llvm::WeakTrackingVH(flag) });
        }
        // A local is re-declared per loop iteration: every store already made re-arms it.
        if (IsFunctionParameterStorage(nv.Storage)) return;
        llvm::IRBuilderBase::InsertPointGuard guard(*builder);
        for (llvm::User* user : llvm::SmallVector<llvm::User*, 8>(nv.Storage->users()))
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                store != nullptr && store->getPointerOperand() == nv.Storage
                && store->getFunction() == nv.OwnFlag->getFunction()
                && !llvm::isa<llvm::ConstantAggregateZero>(store->getValueOperand())
                && !(store->getParent() == llvm::cast<llvm::Instruction>(nv.OwnFlag)->getParent()
                     && store->comesBefore(llvm::cast<llvm::Instruction>(nv.OwnFlag))))
            {
                builder->SetInsertPoint(store->getParent(), std::next(store->getIterator()));
                builder->CreateStore(builder->getInt1(true), nv.OwnFlag);
            }
}

void LLVMBackend::StoreDeclaredMoveInterfaceOwns(const llvm::Value* slot, bool owns)
{
        auto* nv = FindDeclaredMoveInterfaceBinding(slot);
        if (nv == nullptr) return;
        if (!owns) ActivateInterfaceOwnFlag(*nv);
        if (nv->OwnFlagActive && nv->OwnFlag != nullptr && IsInsertBlockLive()
            && nv->OwnFlag->getFunction() == builder->GetInsertBlock()->getParent())
            builder->CreateStore(builder->getInt1(owns), nv->OwnFlag);
}

void LLVMBackend::DropDeclaredMoveInterfaceForStore(const llvm::Value* slot, llvm::Value* incoming)
{
        auto* nv = FindDeclaredMoveInterfaceBinding(slot);
        if (nv == nullptr || !IsInsertBlockLive()) return;
        if (incoming == nullptr || incoming->getType() != GetFatPtrType())
        {
            EmitOwningInterfaceCleanup(*nv);
            return;
        }
        // Storing the box it already holds (`i = c ? i : x`) must not free it, and a box another
        // interface local still views is left (as the `T*` twin leaves it).
        auto* current = builder->CreateExtractValue(
            builder->CreateLoad(GetFatPtrType(), nv->Storage), { 1u });
        llvm::Value* same = builder->CreateICmpEQ(current,
            builder->CreateExtractValue(incoming, { 1u }), "iface_same");
        for (auto& frame : stackNamedVariable)
            for (auto& [name, view] : frame.namedVariable)
            {
                auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(view.Storage);
                if (slot == nullptr || view.Storage == nv->Storage || view.IsOwning
                    || !view.TypeAndValue.IsFatInterfaceValue()
                    || slot->getFunction() != builder->GetInsertBlock()->getParent())
                    continue;
                auto* seen = builder->CreateExtractValue(
                    builder->CreateLoad(GetFatPtrType(), slot), { 1u });
                same = builder->CreateOr(same, builder->CreateICmpEQ(current, seen));
            }
        auto* dropBB = CreateBasicBlock("iface_rebind_drop");
        auto* doneBB = CreateBasicBlock("iface_rebind_done");
        builder->CreateCondBr(same, doneBB, dropBB);
        builder->SetInsertPoint(dropBB);
        EmitOwningInterfaceCleanup(*nv);
        builder->CreateBr(doneBB);
        builder->SetInsertPoint(doneBB);
}

llvm::Value* LLVMBackend::InterfaceSourceSlot(const NamedVariable& value) const
{
        if (!value.FieldName.empty() || value.IsElementAccess) return nullptr;
        return value.TypeAndValue.IsFatInterfaceValue() ? value.Storage : nullptr;
}

std::vector<LLVMBackend::NamedVariable*> LLVMBackend::DeclaredMoveInterfaceBindings()
{
        std::vector<NamedVariable*> owners;
        for (auto frame = stackNamedVariable.rbegin(); frame != stackNamedVariable.rend(); ++frame)
        {
            for (auto& [name, nv] : frame->namedVariable)
                if (IsDeclaredMoveInterface(nv)) owners.push_back(&nv);
            for (auto& [name, nv] : frame->functionArgument)
                if (IsDeclaredMoveInterface(nv)) owners.push_back(&nv);
            if (frame->isFunction) break;
        }
        return owners;
}

void LLVMBackend::DisarmDeclaredMoveInterfacesHolding(llvm::Value* fatValue, llvm::Value* destination)
{
        auto* structType = fatValue == nullptr ? nullptr : llvm::dyn_cast<llvm::StructType>(fatValue->getType());
        if (structType == nullptr || !IsInsertBlockLive()) return;
        const std::vector<NamedVariable*> owners = DeclaredMoveInterfaceBindings();
        if (owners.empty()) return;
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(fatValue);
            constant != nullptr && constant->isNullValue())
            return;
        const bool closure = structType == GetClosureFatPtrType();
        if (!closure && structType != GetFatPtrType())
        {
            // A tuple or struct value carries its interface and closure fields with it.
            for (unsigned i = 0; i < structType->getNumElements(); ++i)
                if (llvm::isa<llvm::StructType>(structType->getElementType(i)))
                    DisarmDeclaredMoveInterfacesHolding(builder->CreateExtractValue(fatValue, { i }),
                                                        destination);
            return;
        }
        const bool plainLocal = llvm::isa_and_nonnull<llvm::AllocaInst>(destination);
        NamedVariable* direct = nullptr;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(fatValue); load != nullptr && !closure)
            direct = FindDeclaredMoveInterfaceBinding(load->getPointerOperand());
        for (NamedVariable* nv : owners)
        {
            if (direct != nullptr && nv != direct) continue;
            if (nv->Storage == destination || (plainLocal && !SlotDiesBefore(nv->Storage, destination)))
                continue;
            ActivateInterfaceOwnFlag(*nv);
            if (!nv->OwnFlagActive || nv->OwnFlag == nullptr
                || nv->OwnFlag->getFunction() != builder->GetInsertBlock()->getParent())
                continue;
            if (direct != nullptr)
            {
                builder->CreateStore(builder->getInt1(false), nv->OwnFlag);
                continue;
            }
            DisarmMoveIfaceIfHolding(*builder, builder->CreateExtractValue(fatValue, { 1u }),
                nv->Storage, nv->OwnFlag, closure, GetFatPtrType());
        }
}

void LLVMBackend::ClearOwningLocalBorrow(const std::string& name)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto* it = frame.FindVisibleLocal(name);
            if (it == nullptr) continue;
            (*it).BorrowsOwningLocal = false;
            if ((*it).RareFields.engaged())
            {
                (*it).RareFields.mut().OwningLocalOrigin.clear();
                (*it).RareFields.mut().IfaceCopyOfOwner.clear();
            }
            if ((*it).RarePtrs.engaged()) (*it).RarePtrs.mut().OwningLocalStorage = nullptr;
            return;
        }
}

void LLVMBackend::NoteInterfaceCopy(const std::string& name, llvm::Value* sourceSlot)
{
        const NamedVariable* source = FindVariableByStorage(sourceSlot);
        if (name.empty() || source == nullptr) return;
        if (source->BorrowsOwningLocal && source->TypeAndValue.IsFatInterfaceValue())
        {
            RecordAssignOwningLocalBorrow(name, source->RareFields.get().OwningLocalOrigin,
                                          source->RarePtrs.get().OwningLocalStorage);
            return;
        }
        if (IsOwningInterfaceValue(*source))
            RecordAssignOwningLocalBorrow(name, FindVariableNameByStorage(sourceSlot), sourceSlot);
}

void LLVMBackend::ReleasePlainInterfaceOwnersHolding(llvm::Value* fatValue, const llvm::Value* argSlot)
{
        if (fatValue == nullptr || fatValue->getType() != GetFatPtrType() || !IsInsertBlockLive()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            for (auto& [name, nv] : frame.namedVariable)
            {
                if (nv.Storage == nullptr || nv.Storage == argSlot || IsDeclaredMoveInterface(nv)
                    || !nv.TypeAndValue.IsFatInterfaceValue() || !IsOwningInterfaceValue(nv))
                    continue;
                auto* current = builder->CreateLoad(GetFatPtrType(), nv.Storage);
                auto* data = builder->CreateExtractValue(current, { 1u });
                auto* same = builder->CreateICmpEQ(data, builder->CreateExtractValue(fatValue, { 1u }));
                auto* kept = builder->CreateSelect(same,
                    llvm::Constant::getNullValue(data->getType()), data);
                moveIfacePlainNulls_.emplace_back(llvm::WeakTrackingVH(builder->CreateStore(kept,
                    builder->CreateStructGEP(GetFatPtrType(), nv.Storage, 1))), llvm::WeakTrackingVH(fatValue));
            }
            if (frame.isFunction) break;
        }
}

bool LLVMBackend::SlotDiesBefore(const llvm::Value* first, const llvm::Value* second)
{
        auto depthOf = [this](const llvm::Value* slot) {
            size_t depth = 0;
            for (auto& frame : stackNamedVariable)
            {
                for (auto& [name, nv] : frame.namedVariable)
                    if (nv.Storage == slot) return depth;
                for (auto& [name, nv] : frame.functionArgument)
                    if (nv.Storage == slot) return depth;
                ++depth;
            }
            return size_t{ 0 };
        };
        return depthOf(first) > depthOf(second);
}

void LLVMBackend::EmitOwningInterfaceCleanup(const NamedVariable& namedVar)
{
        llvm::Value* ownFlag = namedVar.OwnFlagActive ? namedVar.OwnFlag : nullptr;
        // A later hand-on can reach an earlier cleanup (loops), so a binding's bit exists up front.
        if (IsDeclaredMoveInterface(namedVar))
            if (auto* binding = FindDeclaredMoveInterfaceBinding(namedVar.Storage))
            {
                ActivateInterfaceOwnFlag(*binding);
                if (binding->OwnFlagActive) ownFlag = binding->OwnFlag;
            }
        auto* flagSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(ownFlag);
        if (flagSlot != nullptr && flagSlot->getFunction() == builder->GetInsertBlock()->getParent())
        {
            auto* owns = builder->CreateLoad(builder->getInt1Ty(), flagSlot, "own.flag");
            auto* freeBB = CreateBasicBlock("iface_own_free");
            auto* doneBB = CreateBasicBlock("iface_own_done");
            builder->CreateCondBr(owns, freeBB, doneBB);
            builder->SetInsertPoint(freeBB);
            EmitInterfaceBoxRelease(namedVar);
            builder->CreateBr(doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        EmitInterfaceBoxRelease(namedVar);
    }

void LLVMBackend::EmitInterfaceBoxRelease(const NamedVariable& namedVar)
{
        auto* fatVal = builder->CreateLoad(GetFatPtrType(), namedVar.Storage);
        fatVal->setMetadata("cflat.own-cleanup", llvm::MDNode::get(*context, {}));
        if (namedVar.RarePtrs.get().InterfaceReleaseGuardSlot != nullptr)
        {
            // Free only while the guard slot still names this box: a nulled slot was consumed.
            auto* bound = builder->CreateLoad(builder->getPtrTy(), namedVar.RarePtrs.get().InterfaceReleaseGuardSlot);
            auto* data = builder->CreateExtractValue(fatVal, { 1u }, "iface_guard_data");
            auto* freeBB = CreateBasicBlock("iface_guard_free");
            auto* doneBB = CreateBasicBlock("iface_guard_done");
            builder->CreateCondBr(builder->CreateICmpEQ(bound, data), freeBB, doneBB);
            builder->SetInsertPoint(freeBB);
            DeleteInterfaceValue(fatVal, namedVar.TypeAndValue.TypeName, namedVar.Storage);
            builder->CreateBr(doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        DeleteInterfaceValue(fatVal, namedVar.TypeAndValue.TypeName, namedVar.Storage);
    }

llvm::Value* LLVMBackend::BoxProducedClassTempOnHeap(llvm::Value* structVal, const std::string& structName,
                                                     const std::string& ifaceName)
{
        if (structVal == nullptr || !structVal->getType()->isStructTy() || IsCxxRecord(structName)
            || CxxClassUsesCxxAllocator(structName)
            || GetFunction("operator new") == nullptr)
            return nullptr;
        auto* sizeVal = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context),
            module->getDataLayout().getTypeAllocSize(structVal->getType()).getFixedValue());
        NamedVariable szArg;
        szArg.Primary = sizeVal;
        szArg.BaseType = sizeVal->getType();
        auto* heapPtr = CreateOverloadedFunctionCall("operator new", { szArg });
        builder->CreateStore(structVal, heapPtr);
        return BuildInterfaceFatValue(GetOrCreateVTable(structName, ifaceName), heapPtr);
}

bool LLVMBackend::IsOwningUniqueArray(const NamedVariable& namedVar) const
{
        // A core unique wrapper can also own a counted raw `new T[n]` result. Its `_p` field
        // uses the same counted destruction path as a raw pointer; the wrapper has no array
        // syntax, so only explicit raw-array provenance enables this arm.
        if (namedVar.Storage != nullptr && namedVar.BaseType != nullptr
            && namedVar.IsOwning && namedVar.AllocatedByRawNewArray
            && !namedVar.TypeAndValue.Pointer
            && IsCoreUniqueType(namedVar.TypeAndValue.TypeName))
            return namedVar.BaseType->isStructTy();
        // IsOwning is deliberately NOT required: it is set from a scalar's single `new` source and
        // an array has none. `unique` on the declaration is itself the ownership statement here.
        if (namedVar.Storage == nullptr || namedVar.BaseType == nullptr) return false;
        if (namedVar.IsAliasBorrow || namedVar.TypeAndValue.IsAlias) return false;
        if (!namedVar.TypeAndValue.IsUnique
            && !IsCoreUniqueType(namedVar.TypeAndValue.TypeName)) return false;
        if (namedVar.TypeAndValue.ConstArraySize == 0) return false;
        return namedVar.BaseType->isArrayTy();
    }

void LLVMBackend::EmitOwningUniqueArrayCleanup(const NamedVariable& namedVar)
{
        if (!namedVar.TypeAndValue.Pointer && IsCoreUniqueType(namedVar.TypeAndValue.TypeName)
            && namedVar.AllocatedByRawNewArray)
        {
            const auto& uniqueData = GetDataStructure(namedVar.TypeAndValue.TypeName);
            for (size_t i = 0; i < uniqueData.StructFields.size(); i++)
            {
                if (uniqueData.StructFields[i].VariableName != "_p") continue;
                auto* pointerField = CreateStructGEP(
                    namedVar.BaseType, namedVar.Storage, (unsigned)i);
                NamedVariable raw = namedVar;
                raw.Storage = pointerField;
                raw.BaseType = GetType(TypeAndValue{
                    .TypeName = MangledGenericArgument(*this, namedVar.TypeAndValue.TypeName),
                    .Pointer = true});
                raw.TypeAndValue.TypeName = MangledGenericArgument(
                    *this, namedVar.TypeAndValue.TypeName);
                raw.TypeAndValue.Pointer = true;
                raw.TypeAndValue.ConstArraySize = 0;
                EmitOwningPtrCleanup(raw);
                return;
            }
        }
        auto* arrTy = llvm::cast<llvm::ArrayType>(namedVar.BaseType);
        auto* elemTy = arrTy->getElementType();
        uint64_t count = arrTy->getNumElements();
        // `unique T*[2][3]` is six slots in a row.
        while (auto* row = llvm::dyn_cast<llvm::ArrayType>(elemTy))
        {
            count *= row->getNumElements();
            elemTy = row->getElementType();
        }
        bool isIface = namedVar.TypeAndValue.IsFatInterfaceValue();
        bool isCoreUniqueValue = !namedVar.TypeAndValue.Pointer
            && IsCoreUniqueType(namedVar.TypeAndValue.TypeName);
        EmitFixedArrayElementWalkReverse(*builder, namedVar.Storage, elemTy, count,
            [&](llvm::Value* elemPtr) {
            NamedVariable elem = namedVar;
            elem.Storage = elemPtr;
            elem.BaseType = elemTy;
            elem.TypeAndValue.ConstArraySize = 0;
            if (isIface)
                EmitOwningInterfaceCleanup(elem);
            else if (isCoreUniqueValue && elemTy->isStructTy())
            {
                if (auto* dtor = GetOrCreateFullDestructor(namedVar.TypeAndValue.TypeName))
                    builder->CreateCall(dtor->getFunctionType(), dtor, { elemPtr });
            }
            else if (elemTy->isPointerTy())
                EmitOwningPtrCleanup(elem);
        });
    }

void LLVMBackend::RegisterOwnedStringTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        // Idempotent: an SSA value owns exactly one buffer, so it must be freed once.
        // A comparison operand that is an operator+ result is registered here both by
        // TryBinaryOperatorOverload and by the comparison operand pass - dedup avoids a
        // double free at flush.
        for (const auto& e : pendingOwnedStringTemps)
            if (e.first == value) return;
        pendingOwnedStringTemps.emplace_back(value, builder->GetInsertBlock());
    }

void LLVMBackend::RegisterOwnedStringRvalueArguments(const std::vector<NamedVariable>& args)
{
        auto* stringTy = llvm::StructType::getTypeByName(*context, "string");
        if (stringTy == nullptr) return;
        for (const auto& arg : args)
        {
            if (!arg.IsRvalue || ResolveTypeAlias(arg.TypeAndValue.TypeName) != "string"
                || arg.Primary == nullptr || arg.Primary->getType() != stringTy
                || !IsProducedTempValue(arg.Primary))
                continue;
            RegisterOwnedStringTemp(arg.Primary);
        }
    }

bool LLVMBackend::IsPendingOwnedStringTemp(llvm::Value* value) const
{
        if (value == nullptr) return false;
        for (const auto& e : pendingOwnedStringTemps)
            if (e.first == value) return true;
        return false;
    }

bool LLVMBackend::IsStatementOwnedTempBorrowSource(llvm::Value* value)
{
        if (value == nullptr) return false;
        llvm::StructType* stringType = llvm::StructType::getTypeByName(*context, "string");
        std::vector<llvm::Value*> pending{ value };
        std::unordered_set<llvm::Value*> seen;
        while (!pending.empty() && seen.size() < 64)
        {
            llvm::Value* current = pending.back();
            pending.pop_back();
            if (current == nullptr || !seen.insert(current).second) continue;
            const OwnedReturnReleaseTemp* ownedReturn = FindOwnedReturnEntry(current);
            if (ownedReturn != nullptr && ownedReturn->IsOwningPtr) return true;
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(current))
                if (const FunctionSymbol* symbol = call->getCalledFunction() != nullptr
                        ? FindSymbolForFunction(call->getCalledFunction()) : nullptr;
                    symbol != nullptr && !symbol->IsCxx && !symbol->ReturnType.Pointer
                    && !symbol->ReturnType.IsAlias && symbol->ReturnType.IsMove
                    && IsOwningValueType(symbol->ReturnType.TypeName))
                    return true;
            for (llvm::Value* owner : FindPendingStructTempOwnersOf(current))
                for (const auto& temp : pendingOwnedStructTemps)
                    if (temp.Alloca == owner
                        && ResolveTypeAlias(temp.TypeName) != "string"
                        && IsOwningValueType(temp.TypeName))
                        return true;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
                pending.push_back(load->getPointerOperand());
            else if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
                pending.push_back(gep->getPointerOperand());
            else if (auto* cast = llvm::dyn_cast<llvm::CastInst>(current))
                pending.push_back(cast->getOperand(0));
            else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
                for (llvm::Value* incoming : phi->incoming_values()) pending.push_back(incoming);
            else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                pending.push_back(select->getTrueValue());
                pending.push_back(select->getFalseValue());
            }
            else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(current))
                pending.push_back(extract->getAggregateOperand());
            else if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(current))
            {
                pending.push_back(insert->getAggregateOperand());
                pending.push_back(insert->getInsertedValueOperand());
            }
            else if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(current);
                     slot != nullptr && stringType != nullptr && slot->getAllocatedType() == stringType
                     && std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                         [&](const PendingOwnedStructTemp& temp) {
                             return temp.Alloca == slot && ResolveTypeAlias(temp.TypeName) == "string";
                         }))
                for (llvm::User* user : slot->users())
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand()->stripPointerCasts() == slot)
                        pending.push_back(store->getValueOperand());
        }
        return false;
    }

bool LLVMBackend::TryAdoptAliasReturnStringTemp(llvm::Value*& result,
        const TypeAndValue& returnType, bool returnsOwned, bool returnsAlias,
        const std::vector<TypeAndValue>& params, const std::vector<llvm::Value*>& args,
        const std::vector<NamedVariable>* argNVs, bool requireReturnSinkParam)
{
        auto* stringTy = llvm::StructType::getTypeByName(*context, "string");
        if (result == nullptr || stringTy == nullptr || result->getType() != stringTy
            || returnsOwned || returnsAlias || returnType.IsMove || returnType.IsAlias
            || returnType.Pointer || returnType.ElemPointer
            || ResolveTypeAlias(returnType.TypeName) != "string")
            return false;

        struct StringTempSource
        {
            llvm::Value* Value;
            bool TransfersOwner;
        };
        std::vector<StringTempSource> stringTemps;
        for (size_t i = 0; i < params.size() && i < args.size(); ++i)
        {
            const auto& param = params[i];
            if ((requireReturnSinkParam && !param.IsReturnInferredSink)
                || param.Pointer || param.ElemPointer || param.IsAlias || param.IsMove
                || ((param.IsOwningSink || param.IsConsumeInferredSink || param.IsWriteInferredSink)
                    && !param.IsReturnInferredSink)
                || ResolveTypeAlias(param.TypeName) != "string")
                continue;
            llvm::Value* value = args[i];
            if (value == nullptr || value->getType() != stringTy)
                continue;
            const bool paramTransfersOwner = param.IsMove
                || (param.IsOwningSink && OwningSinkConsumesConcrete(param));
            const bool isOwnedRvalue = argNVs != nullptr && i < argNVs->size()
                && (*argNVs)[i].IsRvalue && (*argNVs)[i].TypeAndValue.IsMove;
            const bool isTransferredNamedOwner = argNVs != nullptr && i < argNVs->size()
                && paramTransfersOwner && !(*argNVs)[i].IsRvalue
                && ((*argNVs)[i].IsOwningString || (*argNVs)[i].IsOwning
                    || (*argNVs)[i].IsExplicitMove);
            if (!IsPendingOwnedStringTemp(value) && !isOwnedRvalue && !isTransferredNamedOwner)
                continue;
            auto source = std::find_if(stringTemps.begin(), stringTemps.end(),
                [&](const auto& candidate) { return candidate.Value == value; });
            if (source == stringTemps.end())
                stringTemps.push_back({ value, paramTransfersOwner });
            else
                source->TransfersOwner = source->TransfersOwner || paramTransfersOwner;
        }

        if (stringTemps.empty()) return false;

        auto* resultPtr = builder->CreateExtractValue(result, { 0u }, "aliasret.str.ptr");
        auto* resultLen = builder->CreateExtractValue(result, { 1u }, "aliasret.str.len");
        llvm::Value* selectedAny = builder->getFalse();
        auto* handoffBlock = builder->GetInsertBlock();
        for (const auto& sourceInfo : stringTemps)
        {
            llvm::Value* source = sourceInfo.Value;
            auto* sourcePtr = builder->CreateExtractValue(source, { 0u }, "aliasret.src.ptr");
            auto* sourceLen = builder->CreateExtractValue(source, { 1u }, "aliasret.src.len");
            auto* ptrMatches = builder->CreateICmpEQ(resultPtr, sourcePtr,
                                                     "aliasret.src.ptr.matches");
            auto* sourceOwnedBit = builder->CreateAnd(sourceLen,
                builder->getInt32(0x80000000u), "aliasret.src.owned.bit");
            auto* sourceIsOwned = builder->CreateICmpNE(sourceOwnedBit,
                builder->getInt32(0), "aliasret.src.is.owned");
            auto* selected = builder->CreateAnd(ptrMatches, sourceIsOwned,
                                                "aliasret.src.selected");
            selectedAny = builder->CreateOr(selectedAny, selected, "aliasret.any.selected");

            auto* borrowedLen = builder->CreateAnd(sourceLen, builder->getInt32(0x7FFFFFFF),
                                                   "aliasret.src.borrowed");
            auto* handoffLen = sourceInfo.TransfersOwner
                ? borrowedLen
                : builder->CreateSelect(selected, borrowedLen, sourceLen,
                                        "aliasret.src.len.next");
            auto* updatedSource = builder->CreateInsertValue(source, handoffLen, { 1u },
                                                             "aliasret.src.next");
            for (auto& pending : pendingOwnedStringTemps)
                if (pending.first == source)
                {
                    pending.first = updatedSource;
                    pending.second = handoffBlock;
                }
        }

        auto* resultOwnedLen = builder->CreateOr(resultLen, builder->getInt32(0x80000000u),
                                                 "aliasret.str.owned");
        auto* resultLenNext = builder->CreateSelect(selectedAny, resultOwnedLen, resultLen,
                                                    "aliasret.str.len.next");
        auto* ownedResult = builder->CreateInsertValue(result, resultLenNext, { 1u },
                                                       "aliasret.str.next");
        PropagateProducedTempValue(result, ownedResult);
        result = ownedResult;
        return true;
}

void LLVMBackend::UnregisterOwnedStringTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(pendingOwnedStringTemps,
            [&](const std::pair<llvm::Value*, llvm::BasicBlock*>& e) { return e.first == value; });
    }

void LLVMBackend::RegisterOwnedReturnTemp(llvm::Value* value, const std::string& fnName,
                                 const TypeAndValue& retType, bool checkDiscard)
{
        if (value == nullptr) return;
        bool isOwningPtr = retType.Pointer && value->getType()->isPointerTy()
            && !retType.IsInterface && !retType.ElemPointer && retType.ConstArraySize == 0;
        bool isOwningInterface = retType.IsFatInterfaceValue() && !retType.IsAlias
            && value->getType() == GetFatPtrType();
        if (checkDiscard)
        {
            for (auto& e : ownedReturnTemps_)
                if (e.Value == value) { e.FnName = fnName; break; }
            if (std::none_of(ownedReturnTemps_.begin(), ownedReturnTemps_.end(),
                             [&](const OwnedReturnTemp& e) { return e.Value == value; }))
                ownedReturnTemps_.push_back({ value, fnName });
        }
        for (auto& e : ownedReturnReleaseTemps_)
            if (e.Value == value)
            {
                e.TypeName = retType.TypeName;
                e.AllocAlign = retType.AllocAlignValue;
                e.IsOwningPtr = isOwningPtr;
                e.IsOwningInterface = isOwningInterface;
                return;
            }
        ownedReturnReleaseTemps_.push_back({ value, retType.TypeName,
                                             retType.AllocAlignValue, isOwningPtr, isOwningInterface });
}

void LLVMBackend::PropagateOwnedReturnTemp(llvm::Value* from, llvm::Value* to)
{
        const OwnedReturnTemp* src = FindOwnedReturnEntryForDiagnostic(from);
        if (to == nullptr) return;
        if (src != nullptr)
        {
            OwnedReturnTemp copy = *src;
            copy.Value = to;
            bool replaced = false;
            for (auto& e : ownedReturnTemps_)
                if (e.Value == to) { e = copy; replaced = true; break; }
            if (!replaced) ownedReturnTemps_.push_back(copy);
        }
        const OwnedReturnReleaseTemp* release = FindOwnedReturnEntry(from);
        if (release == nullptr) return;
        OwnedReturnReleaseTemp copy = *release;
        copy.Value = to;
        for (auto& e : ownedReturnReleaseTemps_)
            if (e.Value == to) { e = copy; return; }
        ownedReturnReleaseTemps_.push_back(copy);
}

bool LLVMBackend::IsOwnedCxxPrvalueArgument(const NamedVariable& arg, llvm::Type* structTy) const
{
        // A `move x` names a slot, and a named source is never in the pending list.
        if (!arg.IsRvalue || (arg.IsExplicitMove && !arg.IsCxxPrvalueTemp)) return false;
        auto isOwnedSlot = [&](llvm::Value* value) {
            auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(value);
            return slot != nullptr && slot->getAllocatedType() == structTy
                && std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                    [&](const PendingOwnedStructTemp& e) { return e.Alloca == slot; });
        };
        if (isOwnedSlot(arg.Storage)) return true;
        auto* storageJoin = llvm::dyn_cast_or_null<llvm::PHINode>(arg.Storage);
        if (storageJoin == nullptr || !IsCxxDefaultTernaryStorageJoin(storageJoin)
            || !storageJoin->getType()->isPointerTy() || storageJoin->getNumIncomingValues() == 0)
            return false;
        for (unsigned i = 0; i < storageJoin->getNumIncomingValues(); ++i)
            if (!isOwnedSlot(storageJoin->getIncomingValue(i))) return false;
        return true;
}

bool LLVMBackend::IsCxxRegisterCalleeOwnedSlot(const FunctionSymbol& callee, size_t i) const
{
        if (!callee.IsCxx || !callee.Recipe.hasLowering || i >= callee.Recipe.paramSlots.size()
            || i >= callee.Parameters.size() || callee.Recipe.paramSlots[i].kind == AbiSlot::ByVal)
            return false;
        const TypeAndValue& param = callee.Parameters[i];
        // A reference parameter (`const X&`, `X&&`) is passed as an address, never handed over.
        return !param.Pointer && param.PointerDepth == 0 && !param.IsAlias && !param.IsCxxRef()
            && !param.IsRvalueRef && IsForeignNontrivialCxxClass(param.TypeName)
            && IsCxxParamDestroyedInCallee(param.TypeName);
}

void LLVMBackend::HandOverCxxRegisterArguments(const FunctionSymbol& callee,
                                               const std::vector<llvm::Value*>& addrs,
                                               std::vector<llvm::Value*>& args)
{
        for (size_t i = 0; i < addrs.size() && i < args.size(); ++i)
        {
            if (addrs[i] == nullptr || !IsCxxRegisterCalleeOwnedSlot(callee, i)) continue;
            llvm::Type* classTy = GetType(TypeAndValue{ .TypeName = callee.Parameters[i].TypeName });
            args[i] = builder->CreateLoad(classTy, addrs[i], "cxx.reg.arg");
            if (auto* join = llvm::dyn_cast<llvm::PHINode>(addrs[i]))
                for (unsigned arm = 0; arm < join->getNumIncomingValues(); ++arm)
                    UnregisterOwnedStructTemp(join->getIncomingValue(arm));
            else
                UnregisterOwnedStructTemp(addrs[i]);
        }
}

void LLVMBackend::RegisterCxxDefaultTernaryStorageJoin(llvm::Value* storageJoin)
{
        if (storageJoin != nullptr
            && std::find(cxxDefaultTernaryStorageJoins_.begin(), cxxDefaultTernaryStorageJoins_.end(),
                         storageJoin) == cxxDefaultTernaryStorageJoins_.end())
            cxxDefaultTernaryStorageJoins_.push_back(storageJoin);
}

void LLVMBackend::MarkZeroedMoveStorageJoin(llvm::PHINode* storageJoin)
{
        if (storageJoin != nullptr)
            storageJoin->setMetadata("cflat.zeroed.move.join", llvm::MDNode::get(*context, {}));
}

bool LLVMBackend::RestoreZeroedMoveStorageJoin(llvm::Value* storageJoin, llvm::Value* joinedValue)
{
        auto* storagePhi = llvm::dyn_cast_or_null<llvm::PHINode>(storageJoin);
        auto* valuePhi = llvm::dyn_cast_or_null<llvm::PHINode>(joinedValue);
        if (storagePhi == nullptr || valuePhi == nullptr || builder == nullptr
            || storagePhi->getMetadata("cflat.zeroed.move.join") == nullptr
            || valuePhi->getParent() != storagePhi->getParent()
            || !valuePhi->getType()->isStructTy())
            return false;
        builder->CreateStore(valuePhi, storagePhi);
        storagePhi->setMetadata("cflat.zeroed.move.join", nullptr);
        return true;
}

bool LLVMBackend::IsCxxDefaultTernaryStorageJoin(llvm::Value* storageJoin) const
{
        return storageJoin != nullptr
            && std::find(cxxDefaultTernaryStorageJoins_.begin(), cxxDefaultTernaryStorageJoins_.end(),
                         storageJoin) != cxxDefaultTernaryStorageJoins_.end();
}

void LLVMBackend::HandOverJoinedOwnedTemps(llvm::Value* valueJoin)
{
    llvm::SmallVector<llvm::PHINode*, 4> joins;
    llvm::SmallPtrSet<llvm::PHINode*, 4> seen;
    if (auto* join = llvm::dyn_cast_or_null<llvm::PHINode>(valueJoin))
        if (join->getType()->isStructTy()) joins.push_back(join);
    while (!joins.empty())
    {
        llvm::PHINode* join = joins.pop_back_val();
        if (!seen.insert(join).second) continue;
        for (llvm::Value* incoming : join->incoming_values())
            if (auto* nested = llvm::dyn_cast<llvm::PHINode>(incoming))
                joins.push_back(nested);
            else if (auto* bytes = llvm::dyn_cast<llvm::LoadInst>(incoming))
                UnregisterOwnedStructTemp(bytes->getPointerOperand());
    }
}

bool LLVMBackend::BuildJoinedOwnedTempsInPlace(llvm::Value* storageJoin, llvm::Value* slotValue,
                                               llvm::Type* objectType)
{
    auto* root = llvm::dyn_cast_or_null<llvm::PHINode>(storageJoin);
    auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(slotValue);
    // An sret argument dominates the whole body; a local slot must sit in the entry block.
    if (root == nullptr || objectType == nullptr
        || (slot == nullptr && !llvm::isa_and_nonnull<llvm::Argument>(slotValue)))
        return false;
    if (slot != nullptr
        && (slot->getParent() != &slot->getFunction()->getEntryBlock()
            || slot->getAllocatedType() != objectType))
        return false;
    llvm::SmallVector<llvm::PHINode*, 4> joins{ root };
    llvm::SmallPtrSet<llvm::PHINode*, 4> seen;
    llvm::SmallVector<llvm::AllocaInst*, 4> temps;
    while (!joins.empty())
    {
        llvm::PHINode* join = joins.pop_back_val();
        if (!seen.insert(join).second) continue;
        for (llvm::Value* incoming : join->incoming_values())
        {
            if (auto* nested = llvm::dyn_cast<llvm::PHINode>(incoming))
            {
                joins.push_back(nested);
                continue;
            }
            auto* temp = llvm::dyn_cast<llvm::AllocaInst>(incoming);
            if (temp == nullptr || temp == slotValue || temp->getAllocatedType() != objectType
                || std::none_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                    [&](const PendingOwnedStructTemp& e) { return e.Alloca == temp; }))
                return false;
            if (std::find(temps.begin(), temps.end(), temp) == temps.end()) temps.push_back(temp);
        }
    }
    if (temps.empty()) return false;
    // The slot must dominate every use of the temps it replaces.
    if (slot != nullptr)
    {
        llvm::BasicBlock& entry = slot->getFunction()->getEntryBlock();
        if (&*entry.begin() != slot) slot->moveBefore(entry.begin());
    }
    for (llvm::AllocaInst* temp : temps)
    {
        UnregisterOwnedStructTemp(temp);
        temp->replaceAllUsesWith(slotValue);
    }
    return true;
}

bool LLVMBackend::IsProducedStringCallResult(llvm::Value* value) const
{
        if (IsProducedTempValue(value)) return true;
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        return load != nullptr && load->getMetadata("cflat.abi.call.result") != nullptr;
}

bool LLVMBackend::IsUnownedStringView(const NamedVariable& value) const
{
        return value.Storage == nullptr && value.Primary != nullptr && !value.IsOwningString
            && !value.IsStringLiteral && !value.IsExplicitMove && !value.TypeAndValue.IsMove
            && value.Primary->getType() == llvm::StructType::getTypeByName(*context, "string")
            && !llvm::isa<llvm::Constant>(value.Primary) && !IsPendingOwnedStringTemp(value.Primary);
}

void LLVMBackend::OwnTempReceiverView(NamedVariable& value)
{
        // The call result itself (a field or element read keeps its own ownership rules).
        auto* view = value.Primary;
        if (!value.TempReceiverView || value.Storage != nullptr || view == nullptr
            || view->getType() != llvm::StructType::getTypeByName(*context, "string")
            || llvm::isa<llvm::Constant>(view)
            || value.TypeAndValue.IsMove || value.MovableTempField || value.FromOwningTempField
            || !value.FieldName.empty() || value.IsElementAccess || !GetFunction("operator new"))
            return;
        // A possibly-owned result (an alias return) is queued already; the join takes it over.
        UnregisterOwnedStringTemp(view);
        auto* owned = builder->CreateICmpSLT(builder->CreateExtractValue(view, { 1u }),
            builder->getInt32(0), "sv.owned");
        auto* headBB = builder->GetInsertBlock();
        auto* function = headBB->getParent();
        auto* copyBB = llvm::BasicBlock::Create(*context, "sv.copy", function);
        auto* joinBB = llvm::BasicBlock::Create(*context, "sv.join", function);
        builder->CreateCondBr(owned, joinBB, copyBB);
        builder->SetInsertPoint(copyBB);
        auto* copied = EmitOwnedStringDeepCopy(view);
        auto* copyEnd = builder->GetInsertBlock();
        builder->CreateBr(joinBB);
        builder->SetInsertPoint(joinBB);
        auto* result = builder->CreatePHI(view->getType(), 2, "sv.result");
        result->addIncoming(view, headBB);
        result->addIncoming(copied, copyEnd);
        RegisterOwnedStringTemp(result);
        value.Primary = result;
        value.IsRvalue = true;
        value.TempReceiverView = false;
        lastCallReturnsOwned = true;
}

llvm::Value* LLVMBackend::OwnTupleLiteralStringViews(const NamedVariable& literal, llvm::Value* value)
{
        const auto& elements = literal.RareFields.get().TupleLiteralElements;
        auto* tupleType = llvm::dyn_cast<llvm::StructType>(value->getType());
        if (tupleType == nullptr || tupleType->getNumElements() != elements.size()) return value;
        for (unsigned i = 0; i < elements.size(); ++i)
        {
            const auto& element = elements[i];
            if (element.IsTupleLiteral && tupleType->getElementType(i)->isStructTy())
            {
                auto* inner = builder->CreateExtractValue(value, i);
                if (auto* owned = OwnTupleLiteralStringViews(element, inner); owned != inner)
                    value = builder->CreateInsertValue(value, owned, i);
                continue;
            }
            // The transfer moves an owning field out of its temporary; no copy is needed.
            if (element.MovableTempField || !IsUnownedStringView(element)
                || tupleType->getElementType(i) != element.Primary->getType())
                continue;
            if (IsProducedStringCallResult(element.Primary)) RegisterOwnedStringTemp(element.Primary);
            value = builder->CreateInsertValue(value, EmitOwnedStringDeepCopy(element.Primary), i);
        }
        return value;
}

void LLVMBackend::OwnMoveTupleArguments(const std::vector<TypeAndValue>& params,
                                        const std::vector<NamedVariable>& args,
                                        std::vector<llvm::Value*>& operands)
{
        for (size_t i = 0; i < params.size() && i < args.size() && i < operands.size(); ++i)
            if (params[i].IsMove && !params[i].Pointer && !params[i].IsAlias
                && args[i].IsTupleLiteral && operands[i] != nullptr)
                operands[i] = OwnTupleLiteralStringViews(args[i], operands[i]);
}

bool LLVMBackend::IsProducedTempValue(llvm::Value* value) const
{
        if (value == nullptr) return false;
        if (llvm::isa<llvm::CallBase>(value)) return true;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            load != nullptr && load->getMetadata("cflat.native.ctor.result") != nullptr)
            return true;
        return std::find(nullConditionalTempResults_.begin(), nullConditionalTempResults_.end(),
                         value) != nullConditionalTempResults_.end();
}

void LLVMBackend::PropagateProducedTempValue(llvm::Value* from, llvm::Value* to)
{
        if (from == nullptr || to == nullptr || from == to || !IsProducedTempValue(from)) return;
        if (std::find(nullConditionalTempResults_.begin(), nullConditionalTempResults_.end(), to)
            == nullConditionalTempResults_.end())
            nullConditionalTempResults_.push_back(to);
}

void LLVMBackend::PropagateNullConditionalOwnership(llvm::Value* from, llvm::Value* to)
{
        if (from == nullptr || to == nullptr || from == to) return;
        // The merged load stands in for the access arm's produced temp, so the registration
        // sites downstream must see it as one.
        PropagateProducedTempValue(from, to);
        PropagateOwnedReturnTemp(from, to);
        // An access-arm `new` result that adopted its receiver (`?.self()`) is owned by the merged
        // value: the consumer frees it once, and the null arm owns nothing.
        if (FindOwnedNewTemp(from) != nullptr)
        {
            PropagateOwnedNewTemp(from, to);
            ConsumeOwnedNewTemp(from);
        }
        // A closure temp is registered by the CALL and has no consumer-side registration site to
        // re-find it, so its ledger entry must MOVE to the merged value (a string's does not:
        // the produced-temp sites above re-register that one where it matters).
        if (IsOwnedClosureTemp(from))
        {
            UnregisterOwnedClosureTemp(from);
            RegisterOwnedClosureTemp(to);
        }
}

const LLVMBackend::OwnedReturnReleaseTemp* LLVMBackend::FindOwnedReturnEntry(llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& e : ownedReturnReleaseTemps_)
            if (e.Value == value) return &e;
        return nullptr;
}

const LLVMBackend::OwnedReturnTemp* LLVMBackend::FindOwnedReturnEntryForDiagnostic(llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& e : ownedReturnTemps_)
            if (e.Value == value) return &e;
        return nullptr;
    }

void LLVMBackend::ForgetOwnedReturnTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(ownedReturnTemps_, [&](const OwnedReturnTemp& e) { return e.Value == value; });
        std::erase_if(ownedReturnReleaseTemps_,
                      [&](const auto& e) { return e.Value == value; });
}

const std::string* LLVMBackend::FindOwnedReturnTemp(llvm::Value* value) const
{
        const OwnedReturnTemp* e = FindOwnedReturnEntryForDiagnostic(value);
        return e == nullptr ? nullptr : &e->FnName;
    }

std::vector<LLVMBackend::PendingOwnedPtrTemp> LLVMBackend::TakeJoinArmTemps(llvm::Value* joined)
{
        std::vector<PendingOwnedPtrTemp> taken;
        llvm::SmallVector<llvm::Value*, 8> work{ joined };
        llvm::SmallPtrSet<llvm::Value*, 16> seen;
        while (!work.empty())
        {
            llvm::Value* current = work.pop_back_val();
            if (current == nullptr || !seen.insert(current).second) continue;
            std::erase_if(pendingOwnedPtrTemps, [&](const PendingOwnedPtrTemp& temp) {
                if (temp.Value != current || temp.ConditionalSlot == nullptr) return false;
                taken.push_back(temp);
                return true;
            });
            for (llvm::Value* arm : JoinArmValues(current)) work.push_back(arm);
        }
        return taken;
    }

void LLVMBackend::KeepReturnArmsAlive(llvm::Value* receiver)
{
        while (auto* element = llvm::dyn_cast_or_null<llvm::GEPOperator>(receiver))
            receiver = element->getPointerOperand();
        for (auto& temp : TakeJoinArmTemps(receiver))
            if (!temp.FromReturn) pendingOwnedPtrTemps.push_back(std::move(temp));
    }

bool LLVMBackend::FieldMayHandOutPointer(const std::string& typeName, const std::string& member) const
{
        const auto type = dataStructures.find(typeName);
        return !member.empty() && type != dataStructures.end() && !MemberIsScalarField(typeName, member)
            && std::ranges::any_of(type->second.StructFields,
                                   [&](const auto& field) { return field.VariableName == member; });
    }

void LLVMBackend::LendJoinArmTemps(const llvm::Value* value, std::vector<PendingOwnedPtrTemp> temps)
{
        if (value == nullptr || temps.empty()) return;
        auto& held = lentJoinTemps_[value];
        held.insert(held.end(), temps.begin(), temps.end());
    }

bool LLVMBackend::ReclaimLentJoinTemps(const llvm::Value* value)
{
        auto found = lentJoinTemps_.find(value);
        if (found == lentJoinTemps_.end()) return false;
        // `(z = id(p ?? mk())).v`: the value was stored on the way, so the statement does not own it.
        for (const llvm::User* user : value->users())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                store != nullptr && store->getValueOperand() == value)
            {
                lentJoinTemps_.erase(found);
                return false;
            }
        for (auto& temp : found->second) pendingOwnedPtrTemps.push_back(temp);
        lentJoinTemps_.erase(found);
        return true;
    }

bool LLVMBackend::RegisterDiscardedCoalesceFallback(llvm::Value* joined)
{
        const NullCoalesceJoin* join = FindNullCoalesceJoin(joined);
        if (join == nullptr) return false;
        if (IsOwnedNewTemp(joined))
        {
            RegisterOwnedPtrTemp(joined);
            return true;
        }
        const NullCoalesceFallback& fallback = join->Fallback;
        if (fallback.Slot == nullptr) return false;
        pendingOwnedPtrTemps.push_back({ joined, nullptr, fallback.TypeName, fallback.AllocAlign,
            builder->GetInsertBlock(), nullptr, fallback.Slot, fallback.CountSlot });
        return true;
    }

void LLVMBackend::RegisterOwnedPtrTemp(llvm::Value* value, llvm::Value* releaseGate)
{
        if (releaseGate == nullptr && !lentJoinTemps_.empty() && ReclaimLentJoinTemps(value)) return;
        std::string typeName;
        llvm::Value* rawArrayCount = RawArrayCountOf(value);
        uint64_t allocAlign = 0;
        if (const OwnedReturnReleaseTemp* e = FindOwnedReturnEntry(value);
            e != nullptr && (e->IsOwningPtr || e->IsOwningInterface))
        {
            typeName = e->TypeName;
            allocAlign = e->AllocAlign;
        }
        else if (const OwnedNewTemp* n = FindOwnedNewTemp(value); n != nullptr && !n->TypeName.empty())
        {
            typeName = n->TypeName;
            allocAlign = n->AllocAlign;
        }
        else return;
        for (auto it = pendingOwnedPtrTemps.begin(); it != pendingOwnedPtrTemps.end(); ++it)
        {
            if (it->Value != value) continue;   // idempotent: one buffer, one free
            // An unproven C++ use gates the free; two different gates cannot both be honoured.
            if (releaseGate == nullptr || it->ReleaseGate == releaseGate) return;
            if (it->ReleaseGate == nullptr) it->ReleaseGate = releaseGate;
            else pendingOwnedPtrTemps.erase(it);
            return;
        }
        pendingOwnedPtrTemps.push_back(
            { value, rawArrayCount, typeName, allocAlign, builder->GetInsertBlock(), releaseGate });
        pendingOwnedPtrTemps.back().FromReturn = FindOwnedReturnEntry(value) != nullptr;
    }

void LLVMBackend::RegisterOwnedIfaceRecvTemp(llvm::Value* fatVal, const std::string& ifaceName)
{
        if (fatVal == nullptr) return;
        // Idempotent: one fat box, one dtor and one free.
        for (const auto& t : pendingOwnedPtrTemps)
            if (t.Value == fatVal) return;
        // Entry-block fat slot, zero (data null = no-op free) until this receiver is stored into it.
        // Like ConditionalSlot it survives an arm flush that hoists (`?.` chains) and frees at the
        // statement end, where the slot is read rather than the arm-local SSA value.
        auto* fatTy = GetFatPtrType();
        auto* slot = AllocaAtEntry(fatTy, nullptr, "iface.recv.slot");
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(slot->getParent(), std::next(slot->getIterator()));
            builder->CreateStore(llvm::ConstantAggregateZero::get(fatTy), slot);
        }
        builder->CreateStore(fatVal, slot);
        pendingOwnedPtrTemps.push_back(
            { fatVal, nullptr, ifaceName, 0, builder->GetInsertBlock(), nullptr, slot });
    }

bool LLVMBackend::IsOwningPtrTempValue(llvm::Value* value) const
{
        if (value == nullptr || !value->getType()->isPointerTy()) return false;
        const OwnedReturnReleaseTemp* e = FindOwnedReturnEntry(value);
        if (e != nullptr && e->IsOwningPtr) return true;
        const OwnedNewTemp* n = FindOwnedNewTemp(value);
        return n != nullptr && !n->TypeName.empty();
    }

void LLVMBackend::MarkBoxedClassJoin(llvm::Value* value)
{
        for (auto& entry : ownedReturnReleaseTemps_)
            if (entry.Value == value) entry.IsBoxedClassJoin = true;
}

bool LLVMBackend::IsOwningInterfaceTempValue(llvm::Value* value) const
{
        const OwnedReturnReleaseTemp* e = FindOwnedReturnEntry(value);
        return e != nullptr && e->IsOwningInterface;
    }

// `&(new T)->v` and casts of it name the temp through their pointer operand (operand 0).
static llvm::Value* PtrDerivationBase(llvm::Value* value)
{
        if (llvm::isa<llvm::GetElementPtrInst>(value) || llvm::isa<llvm::BitCastInst>(value)
            || llvm::isa<llvm::AddrSpaceCastInst>(value))
            return llvm::cast<llvm::User>(value)->getOperand(0);
        return nullptr;
    }

bool LLVMBackend::ValueContainsOwningPtrTemp(llvm::Value* value) const
{
        if (value == nullptr) return false;
        llvm::SmallVector<llvm::Value*, 8> work{ value };
        llvm::SmallPtrSet<llvm::Value*, 16> seen;
        while (!work.empty())
        {
            llvm::Value* cur = work.pop_back_val();
            if (cur == nullptr || !seen.insert(cur).second) continue;
            if (IsOwningPtrTempValue(cur)) return true;
            if (const auto* join = FindNullCoalesceJoin(cur))
                for (const auto& arm : join->Arms) work.push_back(arm.Value);
            else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(cur))
                for (llvm::Value* incoming : phi->incoming_values()) work.push_back(incoming);
            else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(cur))
            {
                work.push_back(select->getTrueValue());
                work.push_back(select->getFalseValue());
            }
            else if (llvm::Value* base = PtrDerivationBase(cur)) work.push_back(base);
        }
        return false;
}

void LLVMBackend::CheckUnprovenOwningPtrTempArgs(const llvm::Function* target,
        llvm::ArrayRef<llvm::Value*> args, const std::vector<TypeAndValue>& params,
        bool forceUnknown)
{
        const bool targetProven = !forceUnknown && target != nullptr
            && !target->isDeclaration() && FunctionBodyIsComplete(target);
        for (size_t i = 0; i < args.size() && i < params.size(); ++i)
        {
            llvm::Value* arg = args[i];
            if (arg == nullptr || !arg->getType()->isPointerTy()
                || !ValueContainsOwningPtrTemp(arg)) continue;
            const TypeAndValue& param = params[i];
            const bool owningSink = param.IsMove || param.IsUnique || param.IsInterfaceSink
                || (OwningSinkConsumesConcrete(param)
                    && (param.Pointer || IsOwningValueOrClosureType(param.TypeName)));
            if (owningSink) continue;
            unsigned targetArgIndex = static_cast<unsigned>(i);
            if (targetProven)
            {
                const FunctionSymbol* targetSymbol = FindSymbolForFunction(target);
                if (targetSymbol != nullptr && i < targetSymbol->Parameters.size())
                {
                    if (const auto argIndex = CFlatParameterLLVMIndex(*targetSymbol,
                            static_cast<unsigned>(i)); argIndex.has_value())
                        targetArgIndex = *argIndex;
                    const TypeAndValue& targetParam = targetSymbol->Parameters[i];
                    if (targetParam.IsMove || targetParam.IsUnique || targetParam.IsInterfaceSink
                        || (OwningSinkConsumesConcrete(targetParam)
                            && (targetParam.Pointer
                                || IsOwningValueOrClosureType(targetParam.TypeName))))
                        continue;
                }
                if (!ParameterRetainsArgument(target, targetArgIndex)) continue;
                std::string destKind;
                if (ParameterProvablyRetainsArgument(target, targetArgIndex, destKind)
                    || ParameterMayReachReturn(target, targetArgIndex))
                    continue;
            }
            LogError("cannot pass an owning statement temporary to a callee whose retention "
                     "cannot be proven; bind the temporary to a local or move it into an "
                     "owning sink first");
            return;
        }
}

void LLVMBackend::DropRetainedJoinArmPtrTemps(llvm::Value* callResult,
                                             const llvm::Function* retentionTarget)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(callResult);
        if (call == nullptr) return;
        const llvm::Function* callee = retentionTarget != nullptr
            ? retentionTarget : call->getCalledFunction();
        const bool unproven = callee == nullptr || callee->isDeclaration();
        // A derived argument (&(new T)->v) is followed to its temp only once the callee's body is
        // complete: a later-declared callee keeps the deferred answer of the return flush (T234).
        const bool bodyProven = callee == nullptr || FunctionBodyIsComplete(callee);
        // A call in a `return` operand of a pointer-returning function keeps the return flush's own
        // deferral (T234): gating its temp here would race that answer. Elsewhere it gates like a void one.
        const bool inReturnOperand = returnOperandFunction_ != nullptr
            && call->getFunction() == returnOperandFunction_
            && TypeHoldsPointer(returnOperandFunction_->getReturnType());
        const bool gateSite = !inReturnOperand || callee == nullptr
            || callee->getReturnType()->isVoidTy();
        // The symbol only feeds the two later-body cases below; FindSymbolForFunction scans the
        // whole function table, so a call into a finished CFlat body skips it.
        const bool needsSymbol = callee != nullptr && ((!bodyProven && gateSite)
            || (callee->isDeclaration() && callee->hasName() && !callee->isVarArg()));
        // Looked up on first need: only a pending temp or a derived argument reads it, and
        // nothing below writes the function table.
        std::optional<const FunctionSymbol*> calleeSymbolMemo;
        auto calleeSymbol = [&]() -> const FunctionSymbol* {
            if (!calleeSymbolMemo) calleeSymbolMemo = needsSymbol ? FindSymbolForFunction(callee) : nullptr;
            return *calleeSymbolMemo;
        };
        // A CFlat function declared ahead of its body: an llvm declaration, not a C prototype.
        auto cflatLaterBody = [&] {
            if (callee == nullptr || bodyProven || !gateSite) return false;
            const FunctionSymbol* symbol = calleeSymbol();
            return symbol != nullptr && !symbol->IsCxx && !symbol->IsCInteropDeclaration
                && (!symbol->External || symbol->HasCFlatBody);
        };
        auto cxxDeclaration = [&] {
            if (callee == nullptr || !callee->isDeclaration() || !callee->hasName() || callee->isVarArg())
                return false;
            const FunctionSymbol* symbol = calleeSymbol();
            return symbol != nullptr && symbol->IsCxx;
        };
        // A C++ declaration (body linked later) takes the same gate on a derived argument (B).
        auto cxxLaterBody = [&] { return gateSite && !bodyProven && cxxDeclaration(); };
        auto hasCallGate = [&](llvm::Value* value, unsigned argIndex) {
            if (callee == nullptr) return false;
            for (const auto& temp : pendingOwnedPtrTemps)
            {
                if (temp.Value != value || temp.ReleaseGate == nullptr) continue;
                for (const auto& gate : cxxThisEscapeGates_)
                {
                    const auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
                    if (init != nullptr && init->getPointerOperand() == temp.ReleaseGate
                        && gate.Callee == callee->getName() && gate.ArgIndex == argIndex)
                        return true;
                }
                for (const auto& gate : deferredCallReleaseGates_)
                {
                    const auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
                    if (init == nullptr || init->getPointerOperand() != temp.ReleaseGate) continue;
                    if (std::any_of(gate.Edges.begin(), gate.Edges.end(), [&](const auto& edge) {
                        return edge.Callee == callee->getName() && edge.ArgIndex == argIndex;
                    }))
                        return true;
                }
            }
            return false;
        };
        for (unsigned i = 0; i < call->arg_size(); ++i)
        {
            llvm::Value* argVal = call->getArgOperand(i);
            if (!argVal->getType()->isPointerTy() || IsOwningPtrTempValue(argVal)) continue;
            if (!unproven && !ParameterRetainsArgument(callee, i)) continue;
            // `id(p ?? mk())`: a callee that keeps no handle and returns the argument itself hands the
            // arm's object to the result, whose own use decides (AdoptLaunderedOwningTempResult's rule).
            if (!unproven && retentionTarget == nullptr && ParameterIsExactlyReturned(callee, i))
            {
                auto temps = TakeJoinArmTemps(argVal);
                if (auto held = lentJoinTemps_.find(argVal); held != lentJoinTemps_.end())
                {
                    temps.insert(temps.end(), held->second.begin(), held->second.end());
                    lentJoinTemps_.erase(held);
                }
                LendJoinArmTemps(call, std::move(temps));
            }
            llvm::SmallVector<llvm::Value*, 8> work{ argVal };
            llvm::SmallPtrSet<llvm::Value*, 16> seen;
            while (!work.empty())
            {
                llvm::Value* cur = work.pop_back_val();
                if (cur == nullptr || !seen.insert(cur).second) continue;
                // A T*&& spill temp hands the callee its value: the walk continues at that value.
                if (auto spill = rrefSpillValues_.find(cur); spill != rrefSpillValues_.end())
                {
                    work.push_back(spill->second);
                    continue;
                }
                const bool hasPendingTemp = std::any_of(
                    pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                    [&](const PendingOwnedPtrTemp& p) { return p.Value == cur; });
                if (hasPendingTemp && hasCallGate(cur, i))
                {
                    // The deferred answer controls both normal and unwind cleanup for this temp.
                }
                else if (hasPendingTemp && cxxDeclaration())
                {
                    // The pre-call walk already gave join arms this gate so the invoke's
                    // exceptional pad sees it. Do not replace it with a later gate.
                    if (!hasCallGate(cur, i)) RegisterCxxGatedOwningPtrArg(cur, *callee, i);
                }
                else
                    std::erase_if(pendingOwnedPtrTemps,
                        [&](const PendingOwnedPtrTemp& p) { return p.Value == cur; });
                if (const auto* join = FindNullCoalesceJoin(cur))
                    for (const auto& arm : join->Arms) work.push_back(arm.Value);
                else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(cur))
                    for (llvm::Value* in : phi->incoming_values()) work.push_back(in);
                else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(cur))
                {
                    work.push_back(sel->getTrueValue());
                    work.push_back(sel->getFalseValue());
                }
                else if (llvm::Value* base = PtrDerivationBase(cur))
                {
                    if (bodyProven) work.push_back(base);
                    else if (cflatLaterBody() || cxxLaterBody())
                    {
                        const bool pending = std::any_of(
                            pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                            [&](const PendingOwnedPtrTemp& p) { return p.Value == base; });
                        if (pending)
                        {
                            if (!hasCallGate(base, i))
                                RegisterCxxGatedOwningPtrArg(base, *callee, i);
                        }
                        else if (cxxLaterBody() && IsOwningPtrTempValue(base))
                            RegisterCxxGatedOwningPtrArg(base, *callee, i);
                        else if (cxxLaterBody())
                            work.push_back(base);
                    }
                }
            }
        }
    }

void LLVMBackend::RegisterNonEscapingOwningPtrArgs(llvm::Value* callResult, bool calleeIsCxx)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(callResult);
        if (call == nullptr) return;
        const llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr) return;   // virtual / indirect dispatch: no body to prove
        if (callee->isDeclaration())
        {
            // A C++ body (inline method, wrapper) is linked in after the walk: free behind a gate
            // that ResolveCxxThisEscapeGates opens only on a proof over that body.
            if (!calleeIsCxx || !callee->hasName() || callee->isVarArg()) return;
            for (unsigned i = 0; i < call->arg_size(); ++i)
                RegisterCxxGatedOwningPtrArg(call->getArgOperand(i), *callee, i);
            return;
        }
        for (unsigned i = 0; i < call->arg_size(); ++i)
        {
            llvm::Value* argVal = call->getArgOperand(i);
            if (argVal == nullptr || !argVal->getType()->isPointerTy()) continue;
            const bool directTemp = IsOwningPtrTempValue(argVal) || HoldsLentJoinTemps(argVal);
            if (!directTemp && PtrDerivationBase(argVal) == nullptr) continue;
            if (ParameterRetainsArgument(callee, i)) continue;
            if (directTemp)
            {
                RegisterOwnedPtrTemp(argVal);
                continue;
            }
            llvm::SmallPtrSet<llvm::Value*, 16> seen;
            llvm::Value* value = argVal;
            while (value != nullptr && seen.insert(value).second)
            {
                llvm::Value* base = PtrDerivationBase(value);
                if (base == nullptr) break;
                value = base;
                if (IsOwningPtrTempValue(value))
                {
                    RegisterOwnedPtrTemp(value);
                    break;
                }
            }
        }
    }

void LLVMBackend::RegisterCxxGatedOwningPtrArg(llvm::Value* argVal, const llvm::Function& callee,
                                               unsigned argIndex)
{
        if (!IsOwningPtrTempValue(argVal)) return;
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "cxx.this.release");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        cxxThisEscapeGates_.push_back({ init, callee.getName().str(), argIndex });
        RegisterOwnedPtrTemp(argVal, gateSlot);
    }

bool LLVMBackend::RegisterCxxOwningPtrArgsBeforeCall(const llvm::Function* callee,
                                                     llvm::ArrayRef<llvm::Value*> args,
                                                     bool mayUnwind)
{
        // Same filter as the declaration branch of RegisterNonEscapingOwningPtrArgs; `args` must
        // map 1:1 onto the callee's parameters (a direct, non-lowered call).
        if (callee == nullptr || !callee->isDeclaration() || !callee->hasName() || callee->isVarArg())
            return false;
        for (unsigned i = 0; i < args.size(); ++i)
        {
            if (args[i] == nullptr || !args[i]->getType()->isPointerTy()) continue;
            RegisterCxxGatedOwningPtrArg(args[i], *callee, i);
            if (!mayUnwind) continue;
            bool hasJoin = llvm::isa<llvm::LoadInst>(args[i])
                && FindNullCoalesceJoin(args[i]) != nullptr;
            llvm::SmallVector<llvm::Value*, 8> joinCandidates;
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(args[i]))
                joinCandidates.append(phi->incoming_values().begin(), phi->incoming_values().end());
            else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(args[i]))
            {
                joinCandidates.push_back(select->getTrueValue());
                joinCandidates.push_back(select->getFalseValue());
            }
            for (llvm::Value* candidate : joinCandidates)
                if (llvm::isa<llvm::LoadInst>(candidate)
                    && FindNullCoalesceJoin(candidate) != nullptr)
                {
                    hasJoin = true;
                    break;
                }
            if (!hasJoin) continue;
            llvm::SmallVector<std::pair<llvm::Value*, bool>, 8> work{ { args[i], false } };
            llvm::SmallPtrSet<llvm::Value*, 16> seen;
            while (!work.empty())
            {
                auto [value, isJoinArm] = work.pop_back_val();
                if (value == nullptr || !seen.insert(value).second) continue;
                if (const auto* join = FindNullCoalesceJoin(value))
                    for (const auto& arm : join->Arms) work.push_back({ arm.Value, true });
                else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                    for (llvm::Value* incoming : phi->incoming_values()) work.push_back({ incoming, isJoinArm });
                else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                {
                    work.push_back({ select->getTrueValue(), isJoinArm });
                    work.push_back({ select->getFalseValue(), isJoinArm });
                }
                else if (isJoinArm && IsOwningPtrTempValue(value)
                    && std::any_of(pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                        [&](const PendingOwnedPtrTemp& temp) { return temp.Value == value; }))
                {
                    RegisterCxxGatedOwningPtrArg(value, *callee, i);
                }
            }
        }
        return true;
    }

void LLVMBackend::PreserveRetainedJoinArmTempsBeforeCall(const llvm::Function* callee,
                                                          llvm::ArrayRef<llvm::Value*> args)
    {
        // Same gate as DropRetainedJoinArmPtrTemps: derived arguments wait for a complete body.
        const bool bodyProven = callee == nullptr || FunctionBodyIsComplete(callee);
        auto preserveOwnedTemp = [&](llvm::Value* value) {
            if (!IsOwningPtrTempValue(value)
                || std::none_of(pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                    [&](const PendingOwnedPtrTemp& temp) { return temp.Value == value; }))
                return false;
            if (std::find(unwindCallConsumedTemps_.begin(), unwindCallConsumedTemps_.end(), value)
                == unwindCallConsumedTemps_.end())
                unwindCallConsumedTemps_.push_back(value);
            return true;
        };
        for (unsigned i = 0; i < args.size(); ++i)
        {
            // Forward-declared direct callees use a deferred release gate instead.
            if (callee != nullptr && callee->isDeclaration()) continue;
            if (args[i] == nullptr || !args[i]->getType()->isPointerTy()
                || !ParameterRetainsArgument(callee, i))
                continue;
            llvm::SmallVector<llvm::Value*, 8> work{ args[i] };
            llvm::SmallPtrSet<llvm::Value*, 16> seen;
            while (!work.empty())
            {
                llvm::Value* value = work.pop_back_val();
                if (value == nullptr || !seen.insert(value).second) continue;
                // A T*&& / T* const& spill temp hands the callee its value: follow it.
                if (auto spill = rrefSpillValues_.find(value); spill != rrefSpillValues_.end())
                {
                    work.push_back(spill->second);
                    continue;
                }
                if (const auto* join = FindNullCoalesceJoin(value))
                {
                    for (const auto& arm : join->Arms) work.push_back(arm.Value);
                }
                else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                {
                    if (!preserveOwnedTemp(value))
                        for (llvm::Value* incoming : phi->incoming_values()) work.push_back(incoming);
                }
                else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                {
                    if (!preserveOwnedTemp(value))
                    {
                        work.push_back(select->getTrueValue());
                        work.push_back(select->getFalseValue());
                    }
                }
                else if (llvm::Value* base = bodyProven ? PtrDerivationBase(value) : nullptr)
                    work.push_back(base);
                else preserveOwnedTemp(value);
            }
        }
    }

void LLVMBackend::RegisterDirectOwningPtrArgsBeforeCall(const llvm::Function* callee,
                                                        llvm::ArrayRef<llvm::Value*> args)
    {
        if (callee == nullptr) return;
        // Every effect below needs IsOwningPtrTempValue, which reads only these two ledgers.
        if (ownedReturnReleaseTemps_.empty() && ownedNewTemps_.empty()) return;
        // Both symbol questions are about a declaration: a defined callee needs no lookup.
        const FunctionSymbol* calleeSymbol = callee->isDeclaration() ? FindSymbolForFunction(callee) : nullptr;
        const bool unknownExternal = calleeSymbol != nullptr
            && (calleeSymbol->IsCInteropDeclaration
                || (calleeSymbol->External && !calleeSymbol->HasCFlatBody));
        // CFlatBodyArrivesLater on the same symbol.
        const bool bodyArrivesLater = calleeSymbol != nullptr && !calleeSymbol->IsCxx
            && !calleeSymbol->IsCInteropDeclaration
            && (!calleeSymbol->External || calleeSymbol->HasCFlatBody);
        if (unknownExternal)
        {
            std::vector<TypeAndValue> params(args.size());
            for (size_t i = 0; i < calleeSymbol->Parameters.size(); ++i)
            {
                const auto argIndex = CFlatParameterLLVMIndex(*calleeSymbol, i);
                if (argIndex.has_value() && *argIndex < params.size())
                    params[*argIndex] = calleeSymbol->Parameters[i];
            }
            CheckUnprovenOwningPtrTempArgs(callee, args, params, true);
        }
        const bool inReturnOperand = returnOperandFunction_ != nullptr
            && currentFunction == returnOperandFunction_
            && TypeHoldsPointer(returnOperandFunction_->getReturnType());
        const bool gateSite = !inReturnOperand || callee->getReturnType()->isVoidTy();
        const bool cflatLaterBody = gateSite && bodyArrivesLater;
        if (callee->isDeclaration())
        {
            if (!callee->hasName()) return;
            // An arm's value lives in the arm's block: gate its hoisted ledger entry, or a value whose
            // block dominates this call (the left side of '??').
            std::optional<llvm::DominatorTree> domTree;
            auto armReachesHere = [&](llvm::Value* value) {
                if (std::any_of(pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                        [&](const PendingOwnedPtrTemp& temp) { return temp.Value == value; }))
                    return true;
                auto* made = llvm::dyn_cast<llvm::Instruction>(value);
                return made != nullptr
                    && OwnedTempDominatesHere(made->getParent(), builder->GetInsertBlock(), domTree);
            };
            for (unsigned i = 0; i < args.size(); ++i)
            {
                if (args[i] == nullptr || !args[i]->getType()->isPointerTy()) continue;
                llvm::SmallVector<std::pair<llvm::Value*, bool>, 8> work{ { args[i], false } };
                llvm::SmallPtrSet<llvm::Value*, 16> seen;
                while (!work.empty())
                {
                    auto [value, isJoinArm] = work.pop_back_val();
                    if (value == nullptr || !seen.insert(value).second) continue;
                    const bool owned = IsOwningPtrTempValue(value);
                    const auto* join = FindNullCoalesceJoin(value);
                    auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
                    auto* select = llvm::dyn_cast<llvm::SelectInst>(value);
                    if (join != nullptr || phi != nullptr || select != nullptr)
                    {
                        // An owned join is one owner: gate it, not its arms.
                        if (!owned && join != nullptr)
                            for (const auto& arm : join->Arms) work.push_back({ arm.Value, true });
                        else if (!owned && phi != nullptr)
                            for (llvm::Value* incoming : phi->incoming_values()) work.push_back({ incoming, true });
                        else if (!owned)
                        {
                            work.push_back({ select->getTrueValue(), isJoinArm });
                            work.push_back({ select->getFalseValue(), isJoinArm });
                        }
                    }
                    else if (llvm::Value* base = cflatLaterBody ? PtrDerivationBase(value) : nullptr)
                    {
                        work.push_back({ base, isJoinArm });
                        continue;
                    }
                    if (owned && (!isJoinArm || armReachesHere(value)))
                        RegisterDeferredCallReleaseGate(value, *callee, i);
                }
            }
            return;
        }
        // Same test as post-call registration; here it runs first so an invoke's landing pad
        // owns the temp. RegisterOwnedPtrTemp is idempotent.
        for (unsigned i = 0; i < args.size(); ++i)
        {
            if (args[i] == nullptr || !IsOwningPtrTempValue(args[i])) continue;
            if (ParameterRetainsArgument(callee, i)) continue;
            RegisterOwnedPtrTemp(args[i]);
        }
    }

bool LLVMBackend::CFlatBodyArrivesLater(const llvm::Function* callee) const
{
        if (callee == nullptr || !callee->isDeclaration()) return false;
        const FunctionSymbol* symbol = FindSymbolForFunction(callee);
        return symbol != nullptr && !symbol->IsCxx && !symbol->IsCInteropDeclaration
            && (!symbol->External || symbol->HasCFlatBody);
    }

void LLVMBackend::RegisterDeferredCallReleaseGate(llvm::Value* value,
                                                   const llvm::Function& callee,
                                                   unsigned argIndex)
    {
        if ((!IsOwningPtrTempValue(value) && !IsOwningInterfaceTempValue(value)) || !callee.hasName())
            return;
        auto pending = std::find_if(pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
            [&](const PendingOwnedPtrTemp& temp) { return temp.Value == value; });
        if (pending != pendingOwnedPtrTemps.end() && pending->ReleaseGate != nullptr)
        {
            for (auto& gate : deferredCallReleaseGates_)
            {
                const auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
                if (init == nullptr || init->getPointerOperand() != pending->ReleaseGate) continue;
                const auto edge = std::find_if(gate.Edges.begin(), gate.Edges.end(),
                    [&](const DeferredCallReleaseEdge& item) {
                        return item.Callee == callee.getName() && item.ArgIndex == argIndex;
                    });
                if (edge == gate.Edges.end())
                    gate.Edges.push_back({ callee.getName().str(), argIndex });
                return;
            }
            // Two unrelated release proofs cannot share one gate. Keep the temp if both are
            // required; never replace one proof with a potentially weaker one.
            std::erase_if(pendingOwnedPtrTemps,
                [&](const PendingOwnedPtrTemp& temp) { return temp.Value == value; });
            return;
        }

        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "callee.release.gate");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        deferredCallReleaseGates_.push_back({ init, { { callee.getName().str(), argIndex } } });
        RegisterOwnedPtrTemp(value, gateSlot);
    }

void LLVMBackend::ResolveDeferredCallReleaseGates()
    {
        if (deferredCallReleaseGates_.empty()) return;
        std::vector<DeferredCallReleaseGate> unresolved;
        for (const auto& gate : deferredCallReleaseGates_)
        {
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            if (init == nullptr) continue;
            bool complete = true;
            bool releasable = true;
            for (const auto& edge : gate.Edges)
            {
                const llvm::Function* fn = module->getFunction(edge.Callee);
                if (fn == nullptr || !FunctionBodyIsComplete(fn) || edge.ArgIndex >= fn->arg_size())
                {
                    complete = false;
                    break;
                }
                if (ParameterRetainsArgument(fn, edge.ArgIndex))
                {
                    releasable = false;
                    break;
                }
            }
            if (complete && releasable)
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
            // Before the module's end a "kept" may only mean an implementor whose body is still to come.
            else if ((!complete && releasable) || (!releasable && !interfaceInstancesSettled_))
                unresolved.push_back(gate);
        }
        deferredCallReleaseGates_ = std::move(unresolved);
    }

void LLVMBackend::ResolveCxxThisEscapeGates()
{
        if (cxxThisEscapeGates_.empty()) return;
        std::vector<CxxThisEscapeGate> pending;
        pending.swap(cxxThisEscapeGates_);
        // The link replaced declarations with new Function objects: a memo keyed on a pointer
        // from before it could answer for a stranger at a recycled address.
        paramRetainsMemo_.clear();
        paramRetainsPastCallMemo_.clear();
        NoCurrentFunctionScope noCurrent(this);
        for (const auto& gate : pending)
        {
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            if (init == nullptr) continue;
            const llvm::Function* fn = module->getFunction(gate.Callee);
            // Still a declaration (out-of-line member, library symbol): no proof, keep the leak.
            if (fn == nullptr || fn->isDeclaration() || gate.ArgIndex >= fn->arg_size()) continue;
            if (ParameterRetainsArgument(fn, gate.ArgIndex)) continue;
            init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
    }

/*
 * Return-flush verdict for one pointer temp whose address may reach the returned value.
 *   Keep  - a definite path reaches the return, or the walk hit a limit, or an indirect call.
 *   Free  - nothing reaches the return (no path, no leaf).
 *   Defer - the only possible path runs through callees whose bodies are not emitted yet (a
 *           function declared later, or the one being emitted). The free is emitted now behind
 *           an i1 gate that the end-of-module resolve flips to true only when every leaf proves
 *           its argument does not reach a return. Until then the gate is false: a leak, never an
 *           early free.
 */
bool LLVMBackend::ShouldFreeReturnedPtrTemp(PendingOwnedPtrTemp& temp, const llvm::Value* pendingReturn)
{
        ReturnReachLeaves leaves;
        // The temp's release slot is read only by its release (an unwind pad's included): no escape.
        if (ValueMayReachReturn(temp.Value, 0, true, pendingReturn, &leaves, temp.ConditionalSlot))
            return false;
        if (leaves.Unresolved) return false;
        if (leaves.Edges.empty()) return true;
        for (const auto& edge : leaves.Edges)
            if (edge.Callee.empty()) return false;
        // A cxx release gate already owns this free; a second gate would replace it.
        if (temp.ReleaseGate != nullptr) return false;
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "ret.keep.gate");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        deferredReturnKeepGates_.push_back({ init, std::move(leaves.Edges) });
        temp.ReleaseGate = gateSlot;
        return true;
    }

/*
 * True when every leaf edge is a function with a complete body whose argument does not reach a
 * return, following the leaves of those bodies in turn. An edge with no name, no body (an extern,
 * an indirect call), or a limit answers false: the temp stays kept.
 */
bool LLVMBackend::LeafEdgesProveNoReturn(const std::vector<ReturnReachEdge>& edges,
                                         std::set<std::pair<std::string, unsigned>>& seen)
{
        for (const auto& edge : edges)
        {
            if (edge.Callee.empty()) return false;
            // Already under proof further up (a cycle): its answer is the outer one's to give.
            if (!seen.insert({ edge.Callee, edge.ArgIndex }).second) continue;
            const llvm::Function* fn = module->getFunction(edge.Callee);
            if (fn == nullptr || !FunctionBodyIsComplete(fn) || edge.ArgIndex >= fn->arg_size())
                return false;
            ReturnReachLeaves more;
            if (ParameterMayReachReturn(fn, edge.ArgIndex, 0, &more)) return false;
            if (more.Unresolved || !LeafEdgesProveNoReturn(more.Edges, seen)) return false;
        }
        return true;
    }

void LLVMBackend::ResolveDeferredReturnKeepGates()
{
        if (deferredReturnKeepGates_.empty()) return;
        std::vector<DeferredReturnKeepGate> pending;
        pending.swap(deferredReturnKeepGates_);
        NoCurrentFunctionScope noCurrent(this);
        for (const auto& gate : pending)
        {
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            if (init == nullptr) continue;
            std::set<std::pair<std::string, unsigned>> seen;
            if (LeafEdgesProveNoReturn(gate.Edges, seen))
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
    }

void LLVMBackend::ForgetFunctionEscapeMemo(const llvm::Function* fn)
{
        if (fn == nullptr) return;
        std::erase_if(paramRetainsMemo_, [&](const auto& kv) { return kv.first.first == fn; });
        std::erase_if(paramRetainsInProgress_, [&](const auto& k) { return k.first == fn; });
        std::erase_if(paramRetainsPastCallMemo_, [&](const auto& kv) { return kv.first.first == fn; });
        std::erase_if(paramRetainsPastCallInProgress_, [&](const auto& k) { return k.first == fn; });
        std::erase_if(provableRetainsInProgress_, [&](const auto& k) { return k.first == fn; });
        std::erase_if(borrowingSinkMemo_, [&](const auto& kv) { return kv.first.first == fn; });
        std::erase_if(borrowingSinkInProgress_, [&](const auto& k) { return k.first == fn; });
        std::erase_if(owningLocalBorrowingHelperArgs_, [&](const auto& e) {
            return e.Callee == fn || e.IndirectCaller == fn || e.IndirectTarget == fn;
        });
        // The record ledger holds this raw Function*, which LLVM may hand back to a later
        // Function::Create; an entry outliving its callee would be resolved against a stranger.
        std::erase_if(tempUniqueFieldArgs_, [&](const TempUniqueFieldArg& e) { return e.Callee == fn; });
        // A gate naming this callee is opened (the owner is destroyed as before) and dropped.
        std::erase_if(tempUniqueFieldGates_, [&](const TempUniqueFieldGate& e) {
            if (e.Callee != fn) return false;
            if (auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(e.Gate))
                init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
            return true;
        });
        // Same hazard for the deferred RETURN half: a condition naming this Function* would be
        // re-asked against whatever Function::Create hands the recycled address to next.
        auto namesFn = [&](const std::pair<const llvm::Function*, unsigned>& c) { return c.first == fn; };
        std::erase_if(deferredTempUniqueFieldEscapes_, [&](const DeferredTempUniqueFieldEscape& e) {
            return std::any_of(e.Conds.begin(), e.Conds.end(), namesFn); });
        std::erase_if(pendingLaunderTempUniqueFields_, [&](const PendingLaunderTempUniqueField& e) {
            return std::any_of(e.Conds.begin(), e.Conds.end(), namesFn); });
        std::erase_if(tempUniqueFieldArgs_, [&](const TempUniqueFieldArg& e) {
            return std::any_of(e.LaunderConds.begin(), e.LaunderConds.end(), namesFn); });
        // Same hazard for the borrow-provenance ledger: a recycled Function* would resolve a
        // stranger's calls against this callee's proof, which REJECTS - so drop it here too.
        uniqueFieldBorrowReturns_.erase(fn);
        // The CallInsts INSIDE this body die with it on the discard path, so their addresses
        // recycle too. `fn` is still alive at both call sites, so the parent is still readable.
        std::erase_if(uniqueFieldBorrowResults_, [&](const auto& kv) {
            const auto* inst = llvm::dyn_cast<llvm::Instruction>(kv.first);
            return inst != nullptr && inst->getFunction() == fn;
        });
        std::erase(suspendedFunctions_, fn);
    }

void LLVMBackend::DropModuleEscapeMemo()
{
        paramRetainsMemo_.clear();
        paramRetainsInProgress_.clear();
        paramRetainsPastCallMemo_.clear();
        paramRetainsPastCallInProgress_.clear();
        provableRetainsInProgress_.clear();
        borrowingSinkMemo_.clear();
        borrowingSinkInProgress_.clear();
        tempUniqueFieldArgs_.clear();
        reflectEmitterFns_.clear();
        tempUniqueFieldGates_.clear();
        coreUniqueGetterSource_.clear();
        uniqueReadGetters_.clear();
        owningLocalBorrowingHelperArgs_.clear();
        rawPointerStores_.reset();
        deferredCallReleaseGates_.clear();
        deferredTempUniqueFieldEscapes_.clear();
        pendingLaunderTempUniqueFields_.clear();
        // Both borrow-provenance ledgers are Function*/CallInst*-keyed, so a module rebuild
        // invalidates them exactly as it does the memos above. Two of the three callers of this
        // helper are module rebuilds OUTSIDE ResetForReanalysis, so clearing here is what covers them.
        uniqueFieldBorrowReturns_.clear();
        uniqueFieldBorrowResults_.clear();
        storedPointerJoinOwners_.clear();
        storedPointerJoinOwnerValues_.clear();
        suspendedFunctions_.clear();
    }

void LLVMBackend::SuppressCallerRelease(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(ownedReturnReleaseTemps_,
                      [&](const OwnedReturnReleaseTemp& e) { return e.Value == value; });
        std::erase_if(ownedNewTemps_, [&](const OwnedNewTemp& n) { return n.Value == value; });
        UnregisterOwnedPtrTemp(value);
}

bool LLVMBackend::TernaryArmJoinsOwning(llvm::Value* arm, bool includeOwningLocal)
{
        if (arm == nullptr) return false;
        if (auto* c = llvm::dyn_cast<llvm::Constant>(arm); c != nullptr && c->isNullValue()) return true;
        if (includeOwningLocal)
        {
            if (IsMovedBorrowedPtrValue(arm) || FindRawArrayResult(arm) != nullptr)
                return false;
            const auto nestedArms = JoinArmValues(arm);
            if (!nestedArms.empty())
            {
                for (auto* nestedArm : nestedArms)
                    if (!TernaryArmJoinsOwning(nestedArm, true)) return false;
                return true;
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm))
                if (llvm::isa<llvm::AllocaInst>(load->getPointerOperand()))
                    if (const auto* local = FindVariableByStorage(load->getPointerOperand()))
                    {
                        const bool rawArray = local->AllocatedByRawNewArray
                            && (local->RarePtrs.get().RawArrayLength != nullptr
                                || local->RawArrayLengthStorage != nullptr);
                        if (rawArray) return false;
                        if (local->TypeAndValue.Pointer && local->IsOwning
                            && !local->IsBorrowed && !local->IsAliasBorrow
                            && !local->TypeAndValue.IsAlias && !local->BorrowsOwningLocal
                            && !local->IsRangeForBorrow)
                            return true;
                    }
        }
        if (const auto* raw = FindRawArrayResult(arm);
            raw != nullptr && !raw->Owns && raw->RuntimeOwns != nullptr)
        {
            if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(raw->RuntimeOwns))
                return !constant->isZero();
            return false;
        }
        if (auto source = coreUniqueGetterSource_.find(arm);
            source != coreUniqueGetterSource_.end())
        {
            auto* sourceType = llvm::dyn_cast<llvm::StructType>(source->second->getType());
            if (sourceType != nullptr && sourceType->hasName()
                && IsCoreUniqueType(sourceType->getName().str())
                && FindOwnedReturnEntry(const_cast<llvm::Value*>(source->second)) != nullptr)
                return true;
        }
        if (IsOwningPtrTempValue(arm) || IsMovedOutPtrValue(arm)
            || RawArrayResultOwns(arm)) return true;
        // A bare `new` arm hoisted into its conditional slot (call argument) still owns it.
        for (const auto& temp : pendingOwnedPtrTemps)
            if (temp.Value == arm && temp.ConditionalSlot != nullptr) return true;
        // A nontrivial C++ value returned by value is held in a tracked sret slot. Its loaded
        // SSA value is an owning temporary even though C++ records are not CFlat owning structs.
        std::unordered_set<const llvm::Value*> visiting;
        auto ownsCxxTemp = [&](auto&& self, const llvm::Value* value) -> bool {
            if (value == nullptr || !visiting.insert(value).second) return false;
            auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
            if (st == nullptr || !st->hasName()
                || !IsForeignNontrivialCxxClass(st->getName().str()))
            {
                visiting.erase(value);
                return false;
            }
            bool owns = false;
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value); phi != nullptr)
            {
                owns = phi->getNumIncomingValues() != 0;
                for (unsigned i = 0; owns && i < phi->getNumIncomingValues(); ++i)
                    owns = self(self, phi->getIncomingValue(i));
            }
            if (!owns)
            {
                NamedVariable temp;
                temp.Primary = const_cast<llvm::Value*>(value);
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                    temp.Storage = const_cast<llvm::Value*>(load->getPointerOperand());
                owns = IsOwnedTempValue(temp);
            }
            visiting.erase(value);
            return owns;
        };
        if (ownsCxxTemp(ownsCxxTemp, arm)) return true;
        // An INTERFACE fat value and a by-value OWNING STRUCT both own through the owning-RETURN
        // release ledger, which the pointer-only IsOwningPtrTempValue cannot see. A plain LOAD of
        // a named local/parameter is never in that
        // ledger, so a borrowed struct arm correctly scores non-owning.
        if (IsInterfaceFatValue(arm) || IsOwningValueStructValue(arm))
            return FindOwnedReturnEntry(arm) != nullptr;
        return false;
    }

bool LLVMBackend::CanAdoptUniquePointerJoin(llvm::Value* joined)
{
        if (joined == nullptr || !joined->getType()->isPointerTy()) return false;
        if (JoinHasUnmovedUniqueAdoptionArm(joined)) return false;
        const auto arms = JoinArmValues(joined);
        if (arms.empty()) return false;
        bool hasValueArm = false;
        for (auto* arm : arms)
        {
            if (arm == nullptr) return false;
            if (auto* constant = llvm::dyn_cast<llvm::Constant>(arm);
                constant != nullptr && constant->isNullValue())
                continue;
            hasValueArm = true;
            if (IsMovedBorrowedPtrValue(arm) || FindRawArrayResult(arm) != nullptr
                || !TernaryArmJoinsOwning(arm, true))
                return false;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(arm))
                if (const auto* local = FindVariableByStorage(load->getPointerOperand());
                    local != nullptr && local->AllocatedByRawNewArray
                    && (local->RarePtrs.get().RawArrayLength != nullptr || local->RawArrayLengthStorage != nullptr))
                    return false;
        }
        return hasValueArm;
    }

bool LLVMBackend::JoinHasProvenBorrowedArm(const llvm::Value* joined) const
{
        std::unordered_set<const llvm::Value*> visited;
        std::function<bool(const llvm::Value*)> containsBorrow = [&](const llvm::Value* value) {
            if (value == nullptr || !visited.insert(value).second) return false;
            const NullCoalesceJoin* join = FindNullCoalesceJoin(value);
            if (join == nullptr) return false;
            for (const auto& arm : join->Arms)
                if (arm.IsProvenBorrowed || containsBorrow(arm.Value)) return true;
            return false;
        };
        return containsBorrow(joined);
    }

bool LLVMBackend::JoinHasUnmovedUniqueAdoptionArm(const llvm::Value* joined) const
{
        std::unordered_set<const llvm::Value*> visited;
        auto hasUnmovedUniqueOwner = [&](const llvm::Value* storage) {
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(storage))
                storage = load->getPointerOperand();
            const auto* local = FindVariableByStorage(storage);
            if (local == nullptr || local->IsElementAccess) return false;
            if (local->TypeAndValue.IsUnique || IsCoreUniqueType(local->TypeAndValue.TypeName))
                return true;
            return local->IsOwning && local->TypeAndValue.IsMove
                && IsFunctionParameter(FindVariableNameByStorage(storage));
        };
        std::function<bool(const llvm::Value*)> contains = [&](const llvm::Value* value) {
            if (value == nullptr || !visited.insert(value).second) return false;
            const NullCoalesceJoin* join = FindNullCoalesceJoin(value);
            if (join == nullptr) return false;
            for (const auto& joinArm : join->Arms)
            {
                const llvm::Value* arm = joinArm.Value;
                if (arm != nullptr && !IsMovedOutPtrValue(const_cast<llvm::Value*>(arm)))
                {
                    if (joinArm.IsUnmovedUniqueField) return true;
                    auto source = coreUniqueGetterSource_.find(arm);
                    if (source != coreUniqueGetterSource_.end())
                        if (hasUnmovedUniqueOwner(source->second)) return true;
                    if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(arm);
                        load != nullptr && hasUnmovedUniqueOwner(load->getPointerOperand()))
                        return true;
                }
                if (contains(arm)) return true;
            }
            return false;
        };
        return contains(joined);
}

bool LLVMBackend::IsOwningValueStructValue(llvm::Value* value)
{
        if (value == nullptr) return false;
        auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
        if (st == nullptr) return false;
        if (st->hasName() && (st->getName() == "string" || st->getName() == "__iface_fat_ptr"
                              || st->getName() == "__closure_fat_ptr"))
            return false;
        // The registry key is normally the struct's own name (GetDataStructure's fast path).
        if (st->hasName())
            if (auto it = dataStructures.find(st->getName().str());
                it != dataStructures.end() && it->second.StructType == st)
                return IsOwningValueType(it->first);
        for (const auto& [name, ds] : dataStructures)
            if (ds.StructType == st) return IsOwningValueType(name);
        return false;
    }

void LLVMBackend::RegisterNonOwningStructJoin(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* v : nonOwningStructJoins_)
            if (v == value) return;
        nonOwningStructJoins_.push_back(value);
    }

bool LLVMBackend::IsNonOwningStructJoin(llvm::Value* value) const
{
        if (value == nullptr) return false;
        for (auto* v : nonOwningStructJoins_)
            if (v == value) return true;
        return false;
    }

bool LLVMBackend::IsInterfaceFatValue(const llvm::Value* value) const
{
        if (value == nullptr) return false;
        auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
        return st != nullptr && st->hasName() && st->getName() == "__iface_fat_ptr";
    }

void LLVMBackend::ClearOwnedResultChannels()
{
        lastOwningResult = false;
        lastCallReturnsOwned = false;
        lastAllocAlignment = 0;
        lastCallReturnsAllocAlign = 0;
    }

void LLVMBackend::PropagateMovedBorrowedPtrValue(llvm::Value* trueValue, llvm::Value* falseValue,
                                        llvm::Value* joined)
{
        if (joined == nullptr || !joined->getType()->isPointerTy()) return;
        auto isNullArm = [](llvm::Value* arm) {
            auto* c = llvm::dyn_cast_or_null<llvm::Constant>(arm);
            return c != nullptr && c->isNullValue();
        };
        std::string origin;
        bool trueBorrowMove  = IsMovedBorrowedPtrValue(trueValue, &origin);
        bool falseBorrowMove = IsMovedBorrowedPtrValue(falseValue, trueBorrowMove ? nullptr : &origin);
        if (!trueBorrowMove && !falseBorrowMove) return;
        if (!trueBorrowMove && !isNullArm(trueValue)) return;
        if (!falseBorrowMove && !isNullArm(falseValue)) return;
        RegisterMovedBorrowedPtrValue(joined, origin);
        // Mirror for the field-hop narrowing, off the SAME arm `origin` was taken from, or a
        // diagnostic downstream prescribes `move <param>` for a value that is a field of it.
        if (trueBorrowMove ? IsMovedBorrowedThroughField(trueValue)
                           : IsMovedBorrowedThroughField(falseValue))
            RegisterMovedBorrowedThroughField(joined);
    }

bool LLVMBackend::PropagateTernaryOwnership(llvm::Value* trueValue, llvm::Value* falseValue,
                                            llvm::Value* joined, bool includeOwningLocal)
{
        if (joined == nullptr) return false;
        bool owningStructJoin = IsOwningValueStructValue(joined);
        bool strictJoin = joined->getType()->isPointerTy() || IsInterfaceFatValue(joined)
            || owningStructJoin;
        auto armJoinsOwning = [&](llvm::Value* arm) {
            return TernaryArmJoinsOwning(arm, includeOwningLocal);
        };
        bool mixedPtrJoin = strictJoin
            && (!armJoinsOwning(trueValue) || !armJoinsOwning(falseValue));
        // Diagnostic lookup: a suppressed arm must still hand its FnName to the join, or a
        // discarded nested mixed ternary stops being reported.
        if (FindOwnedReturnEntryForDiagnostic(trueValue) != nullptr)
            PropagateOwnedReturnTemp(trueValue, joined);
        else
            PropagateOwnedReturnTemp(falseValue, joined);
        PropagateMovedBorrowedPtrValue(trueValue, falseValue, joined);
        if (mixedPtrJoin)
        {
            SuppressCallerRelease(joined);
            // A joined value carries no runtime owned bit, so suppression must be recorded by
            // VALUE identity: a destination reads it to borrow instead of adopting. The same
            // identity is used to reject a direct interface receiver, whose selected PHI arm
            // cannot be proven safe to release after dispatch.
            bool interfaceArmOwnershipDisagrees = IsInterfaceFatValue(joined)
                && armJoinsOwning(trueValue) != armJoinsOwning(falseValue);
            if (owningStructJoin || interfaceArmOwnershipDisagrees)
                RegisterNonOwningStructJoin(joined);
            return true;
        }
        if (IsOwnedNewTemp(trueValue))
            PropagateOwnedNewTemp(trueValue, joined);
        else
            PropagateOwnedNewTemp(falseValue, joined);
        // The join owns a hoisted call-argument `new` arm: drop its slot and ledger entry so no
        // enclosing join re-hoists it (one owner, one free).
        for (llvm::Value* arm : { trueValue, falseValue })
        {
            if (!IsOwnedNewTemp(arm)) continue;
            bool hoisted = std::any_of(pendingOwnedPtrTemps.begin(), pendingOwnedPtrTemps.end(),
                [&](const PendingOwnedPtrTemp& t) { return t.Value == arm && t.ConditionalSlot != nullptr; });
            if (!hoisted) continue;
            std::erase_if(ownedNewTemps_, [&](const OwnedNewTemp& n) { return n.Value == arm; });
            UnregisterOwnedPtrTemp(arm);
        }
        // A join of `move` arms carries the detachment out on the JOINED value, so a receiver can
        // still recognise the result as owning by value identity rather than by a sticky flag.
        if (IsMovedOutPtrValue(trueValue) || IsMovedOutPtrValue(falseValue))
            RegisterMovedOutPtrValue(joined);
        return false;
    }

void LLVMBackend::PropagateFatInterfaceJoin(llvm::Value* trueValue, llvm::Value* falseValue, llvm::Value* joined)
{
        if (!IsInterfaceFatValue(joined)) return;
        std::string trueIface = FindFatInterfaceValueTypeName(trueValue);
        std::string falseIface = FindFatInterfaceValueTypeName(falseValue);
        std::string ifaceName;
        if (!trueIface.empty() && !falseIface.empty() && trueIface != falseIface)
            ifaceName = kAmbiguousFatInterface;
        else
            ifaceName = !trueIface.empty() ? trueIface : falseIface;
        RegisterFatInterfaceValueTypeName(joined, ifaceName);
    }

bool LLVMBackend::ClosureParameterMayEscape(const llvm::Function* fn, unsigned argIndex)
{
        if (fn == nullptr || argIndex >= fn->arg_size() || !FunctionBodyIsComplete(fn)) return true;
        const llvm::Argument* root = fn->getArg(argIndex);
        if (root->getType() != GetClosureFatPtrType()) return true;

        llvm::SmallPtrSet<const llvm::Value*, 32> aggregateSeen;
        llvm::SmallPtrSet<const llvm::Value*, 32> environmentSeen;
        std::vector<std::pair<const llvm::Value*, bool>> work{{root, false}};
        while (!work.empty())
        {
            auto [value, isEnvironment] = work.back();
            work.pop_back();
            auto& seen = isEnvironment ? environmentSeen : aggregateSeen;
            if (!seen.insert(value).second) continue;
            for (const llvm::User* user : value->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
                if (inst == nullptr) return true;
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (store->getValueOperand() != value) continue;
                    const llvm::Value* destination = llvm::getUnderlyingObject(
                        store->getPointerOperand());
                    if (!llvm::isa<llvm::AllocaInst>(destination)) return true;
                    work.push_back({destination, isEnvironment});
                    continue;
                }
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    if (llvm::isa<llvm::AllocaInst>(value))
                        work.push_back({load, isEnvironment});
                    continue;
                }
                if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(inst))
                {
                    if (extract->getAggregateOperand() != value || extract->getNumIndices() == 0)
                        continue;
                    if (extract->getIndices()[0] == 1)
                        work.push_back({extract, true});
                    continue;
                }
                if (const auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(inst))
                {
                    if (insert->getInsertedValueOperand() == value)
                        work.push_back({insert, false});
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (IsRegisteredClosureCopyFunction(callee))
                    {
                        work.push_back({call, false});
                        continue;
                    }
                    if (callee == nullptr && isEnvironment) continue;
                    for (const llvm::Value* arg : call->args())
                        if (arg == value) return true;
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst)
                    || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst)
                    || llvm::isa<llvm::PtrToIntInst>(inst)
                    || llvm::isa<llvm::IntToPtrInst>(inst)
                    || llvm::isa<llvm::BinaryOperator>(inst)
                    || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    work.push_back({inst, isEnvironment});
                }
            }
        }
        return false;
}

bool LLVMBackend::InterfaceDispatchMayRetainReceiver(const llvm::CallBase* call, int depth)
{
        auto* md = call->getMetadata("cflat.iface-dispatch");
        if (md == nullptr || md->getNumOperands() != 3 || depth > kMaxRetainDepth) return true;
        auto text = [&](unsigned i) {
            auto* s = llvm::dyn_cast<llvm::MDString>(md->getOperand(i));
            return s != nullptr ? s->getString().str() : std::string{};
        };
        const std::string ifaceName = text(0);
        const InterfaceMethod* method = FindInterfaceMethod(ifaceName, text(1),
                                                            std::strtoul(text(2).c_str(), nullptr, 10));
        std::vector<std::string> impls;
        if (method == nullptr || !EnumerateInterfaceImplementors(ifaceName, impls)) return true;
        for (const std::string& impl : impls)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(impl, *method);
            if (fn == nullptr || !FunctionBodyIsComplete(fn) || ParameterRetainsArgument(fn, 0, depth))
                return true;
        }
        return false;
    }

LLVMBackend::CoreByteMove LLVMBackend::CoreByteMoveOf(const llvm::Function* fn) const
{
        if (fn == nullptr || !fn->getName().contains("__core_")) return CoreByteMove::None;
        auto isCore = [&](const char* name) {
            auto it = functionTable.find(name);
            return it != functionTable.end() && std::ranges::any_of(it->second, [&](const FunctionSymbol& sym) {
                return sym.IsCoreLibraryFunction && sym.Function == fn; });
        };
        if (isCore("__core_copy_chars")) return CoreByteMove::Chars;
        if (isCore("__core_shift_slots")) return CoreByteMove::Slots;
        return CoreByteMove::None;
    }

bool LLVMBackend::ParameterRetainsArgument(const llvm::Function* fn, unsigned argIndex, int depth)
{
        // A va_arg slot is a C boundary: it cannot retain caller ownership and has no body to walk.
        if (fn == nullptr) return true;
        if (fn->isVarArg() && argIndex >= fn->arg_size()) return false;
        if (CoreByteMoveOf(fn) != CoreByteMove::None) return false;
        if (argIndex >= fn->arg_size() || depth > kMaxRetainDepth) return true;
        // __strconcat copies each segment's bytes into a fresh allocation and stores no input
        // pointer, so its pointer table and segments never outlive the call.
        if (fn == module->getFunction("__strconcat")) return false;
        // Gate before consulting the memo: a half-emitted body can later grow an escaping use.
        if (!FunctionBodyIsComplete(fn)) return true;
        auto key = std::make_pair(fn, argIndex);
        if (auto it = paramRetainsMemo_.find(key); it != paramRetainsMemo_.end()) return it->second;
        if (!paramRetainsInProgress_.insert(key).second) return true;   // cycle: assume retaining
        bool retains = OwningPtrEscapes(fn->getArg(argIndex), depth);
        paramRetainsInProgress_.erase(key);
        paramRetainsMemo_[key] = retains;
        return retains;
    }

bool LLVMBackend::FunctionBodyIsComplete(const llvm::Function* fn) const
{
        if (fn == nullptr || fn == currentFunction) return false;
        if (std::find(suspendedFunctions_.begin(), suspendedFunctions_.end(), fn)
            != suspendedFunctions_.end()) return false;
        return FunctionBodyIsReadable(fn);
    }

bool LLVMBackend::FunctionBodyIsReadable(const llvm::Function* fn) const
{
        if (fn == nullptr || fn->isDeclaration()) return false;
        for (const auto& bb : *fn)
            if (cflat_llvm::GetTerminatorOrNull(&bb) == nullptr) return false;
        return true;
    }

bool LLVMBackend::ParameterRetainsArgumentPastCall(const llvm::Function* fn, unsigned argIndex,
                                                   int depth)
{
        // Only the variadic portion gets the axiom; declared parameters use the ordinary walk.
        if (fn == nullptr) return true;
        if (fn->isVarArg() && argIndex >= fn->arg_size()) return false;
        if (CoreByteMoveOf(fn) != CoreByteMove::None) return false;
        if (argIndex >= fn->arg_size() || depth > kMaxRetainDepth) return true;
        auto key = std::make_pair(fn, argIndex);
        if (auto it = paramRetainsPastCallMemo_.find(key); it != paramRetainsPastCallMemo_.end())
            return it->second;
        if (!FunctionBodyIsComplete(fn)) return true;
        if (!paramRetainsPastCallInProgress_.insert(key).second) return true;   // cycle: retaining
        bool retains = OwningPtrEscapes(fn->getArg(argIndex), depth, /*returnIsEscape*/ false);
        paramRetainsPastCallInProgress_.erase(key);
        paramRetainsPastCallMemo_[key] = retains;
        return retains;
    }

/*
 * The tracked pointer's memory is handed to a destructor and then written back over. Proof: the
 * callee is the registered destructor of struct type S, the argument is the tracked address, and
 * a later store in the same block puts an S back at that address. Freeing a field the callee does
 * NOT overwrite is left answering "retains" - no proof, so no caller-side release.
 */
bool LLVMBackend::CallIsOverwrittenFieldDestructor(const llvm::CallBase* call,
                                                   const llvm::Value* tracked) const
{
        if (call == nullptr || call->arg_size() != 1 || call->getArgOperand(0) != tracked)
            return false;
        const llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr) return false;
        // Only a later store over the slot can match; most calls have none, so look before the struct scan.
        bool storedOver = false;
        for (const llvm::Instruction* i = call->getNextNode(); i != nullptr && !storedOver; i = i->getNextNode())
            if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(i))
                storedOver = st->getPointerOperand() == tracked;
        if (!storedOver) return false;
        llvm::Type* fieldType = nullptr;
        for (const auto& [name, ds] : dataStructures)
            if (ds.Destructor == callee)
            {
                fieldType = ds.StructType;
                break;
            }
        if (fieldType == nullptr && callee->getName() == "string.dtor")
            fieldType = llvm::StructType::getTypeByName(*context, "string");
        if (fieldType == nullptr) return false;
        for (const llvm::Instruction* i = call->getNextNode(); i != nullptr; i = i->getNextNode())
            if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(i))
                if (st->getPointerOperand() == tracked
                    && st->getValueOperand()->getType() == fieldType) return true;
        return false;
    }

/*
 * A named owning interface local switched on: the arm binding is a copy of the owner's box.
 * Null the owner's data field right before each instruction that consumes the box (operator
 * delete, a retaining or move-sink callee). Plain stores and returns are borrows: the owner
 * keeps the box and its scope exit frees it once.
 */
void LLVMBackend::NullOwnerAtConsumption(llvm::Value* dataPtr, llvm::StoreInst* bindStore,
                                         llvm::Value* ownerSlot)
{
        if (dataPtr == nullptr || bindStore == nullptr || ownerSlot == nullptr) return;
        llvm::Value* bindingSlot = bindStore->getPointerOperand();
        llvm::SmallPtrSet<const llvm::Value*, 16> seen;
        llvm::SmallVector<llvm::Value*, 16> work;
        llvm::SmallVector<llvm::Instruction*, 8> consumers;
        seen.insert(bindingSlot);
        seen.insert(dataPtr);
        work.push_back(bindingSlot);
        work.push_back(dataPtr);
        while (!work.empty())
        {
            llvm::Value* x = work.pop_back_val();
            for (llvm::User* u : x->users())
            {
                auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) continue;
                // The binding slot yields the box through its loads; the box itself is carried by GEPs and casts.
                if (x == bindingSlot)
                {
                    if (llvm::isa<llvm::LoadInst>(inst) && seen.insert(inst).second) work.push_back(inst);
                    continue;
                }
                if (llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::ICmpInst>(inst)) continue;
                // A plain store or return of the raw binding is a borrow (raw lifetimes are untracked).
                if (llvm::isa<llvm::StoreInst>(inst) || llvm::isa<llvm::ReturnInst>(inst)) continue;
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::CastInst>(inst))
                {
                    if (seen.insert(inst).second) work.push_back(inst);
                    continue;
                }
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    bool consumes = callee == nullptr || callee->getName().contains("operator delete");
                    for (unsigned i = 0; i < call->arg_size() && !consumes; ++i)
                        if (call->getArgOperand(i) == x && ParameterRetainsArgument(callee, i))
                            consumes = true;
                    if (consumes) consumers.push_back(call);
                }
            }
        }
        // Each consumer runs on its own path, so the null store sits on exactly the consuming paths.
        for (llvm::Instruction* consumer : consumers)
        {
            llvm::IRBuilder<> at(consumer);
            at.CreateStore(llvm::ConstantPointerNull::get(at.getPtrTy()),
                           at.CreateStructGEP(GetFatPtrType(), ownerSlot, 1));
        }
}

bool LLVMBackend::OwningPtrEscapes(const llvm::Value* root, int depth, bool returnIsEscape)
{
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        visited.insert(root);
        work.push_back(root);
        while (!work.empty())
        {
            if (visited.size() > kMaxRetainUses) return true;
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) return true;
                if (llvm::isa<llvm::ICmpInst>(inst)) continue;      // a bool result cannot retain
                if (llvm::isa<llvm::ReturnInst>(inst)) { if (returnIsEscape) return true; continue; }
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (st->getValueOperand() != v)
                    {
                        // Writing THROUGH the pointer: a scalar, an already-tracked value, a fresh
                        // allocation or a `move` param is fine - a CALLER-owned pointer is not.
                        if (visited.contains(st->getValueOperand())) continue;
                        if (TypeHoldsPointer(st->getValueOperand()->getType())
                            && StoredValueMayBeCallerOwned(st->getValueOperand(), 0)) return true;
                        continue;
                    }
                    // The tracked value is parked in a stack slot (the parameter prologue shape,
                    // or an element of a frame-local array such as an interpolation's pointer
                    // table): track the SLOT, so every later read of it - or of one field or
                    // element of it - is judged by these same rules. Any other destination is a
                    // global or a non-frame pointer.
                    const llvm::Value* base = st->getPointerOperand();
                    while (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(base))
                        base = gep->getPointerOperand();
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(base);
                    if (slot == nullptr) return true;
                    if (visited.insert(slot).second) work.push_back(slot);
                    continue;
                }
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    // A scalar read THROUGH the pointer stops here; a pointer (or an aggregate
                    // holding one) dies with the pointee's destructor, so keep following it. A
                    // whole read out of a tracked SLOT is followed whatever its type: a union
                    // lowers to a byte blob the type walk cannot see the pointer through.
                    if ((llvm::isa<llvm::AllocaInst>(v) || TypeHoldsPointer(ld->getType()))
                        && visited.insert(ld).second) work.push_back(ld);
                    continue;
                }
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr)
                    {
                        // An interface dispatch: calling the loaded slot keeps nothing, and the
                        // receiver is judged against every implementor. Other indirect calls escape.
                        if (call->getMetadata("cflat.iface-dispatch") == nullptr) return true;
                        for (unsigned i = 0; i < call->arg_size(); ++i)
                            if (call->getArgOperand(i) == v
                                && (i != 0 || InterfaceDispatchMayRetainReceiver(call, depth + 1)))
                                return true;
                        continue;
                    }
                    if (CallIsPointerOpaqueIntrinsic(callee))
                    {
                        // llvm.mem* with the tracked pointer as SOURCE (operand 1) copies the
                        // pointee's bytes - including any pointer it owns - out of the call.
                        // The destination case is symmetric: caller-owned bytes copied into the
                        // tracked pointee can park an owner there without a StoreInst to inspect.
                        if (callee->getName().starts_with("llvm.mem") && call->arg_size() > 1)
                        {
                            if (call->getArgOperand(1) == v) return true;
                            if (call->getArgOperand(0) == v
                                && TypeHoldsPointer(call->getArgOperand(1)->getType())
                                && StoredValueMayBeCallerOwned(call->getArgOperand(1), depth + 1))
                                return true;
                        }
                        continue;
                    }
                    // The callee destroys a FIELD of the tracked memory and writes a replacement
                    // back over it: a use that ends, not a handle the callee kept.
                    if (CallIsOverwrittenFieldDestructor(call, v)) continue;
                    bool passedAsArg = false;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                    {
                        if (call->getArgOperand(i) != v) continue;
                        passedAsArg = true;
                        if (!ParameterRetainsArgument(callee, i, depth + 1)) continue;
                        // Retained ONLY by being handed back: the pointer is in MY frame again,
                        // so keep walking the result rather than answering "retains".
                        if (ParameterRetainsArgumentPastCall(callee, i, depth + 1)) return true;
                        if (visited.insert(call).second) work.push_back(call);
                    }
                    if (!passedAsArg) return true;                  // used as the callee operand
                    continue;
                }
                if (const auto* ev = llvm::dyn_cast<llvm::ExtractValueInst>(inst))
                {
                    // Projecting a `string`'s length out of the aggregate copies a scalar; only a
                    // pointer projection can still name the pointee's memory.
                    if (TypeHoldsPointer(ev->getType()) && visited.insert(ev).second)
                        work.push_back(ev);
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    if (visited.insert(inst).second) work.push_back(inst);
                    continue;
                }
                return true;   // ptrtoint, atomics, anything unmodelled: assume it escapes
            }
        }
        return false;
    }

bool LLVMBackend::MemoryOutlivesCall(const llvm::Value* ptr, std::string& destKind, int depth) const
{
        if (ptr == nullptr || depth > kMaxRetainDepth) return false;
        const llvm::Value* obj = llvm::getUnderlyingObject(ptr);
        if (llvm::isa<llvm::GlobalVariable>(obj))
        {
            destKind = "a global";
            outlivingMemoryArg_ = nullptr;
            return true;
        }
        if (const auto* arg = llvm::dyn_cast<llvm::Argument>(obj))
        {
            // An in-place ctor's result slot is its return value, answered by the return walk.
            if (arg == InPlaceCtorSretArg(arg->getParent())) return false;
            destKind = std::format("memory the caller supplied through {}",
                DescribeCalleeParameter(arg->getParent(), arg->getArgNo()));
            outlivingMemoryArg_ = arg;
            return true;
        }
        if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(obj))
            return MemoryOutlivesCall(ld->getPointerOperand(), destKind, depth + 1)
                || SlotHoldsOutlivingPointer(ld->getPointerOperand(), destKind, depth + 1);
        // getUnderlyingObject stops at a join, so ask the arms: `c ? &g : &g2` is a destination
        // this walk otherwise reads as neither global nor argument, and accepts.
        if (llvm::isa<llvm::SelectInst>(obj) || llvm::isa<llvm::PHINode>(obj))
            return JoinAddressOutlivesCall(llvm::cast<llvm::Instruction>(obj), destKind, depth);
        return false;   // alloca, fresh allocation, unrecognized: no proof, so accept
    }

/* A joined destination may outlive the call when any reachable arm names longer-lived memory. */
bool LLVMBackend::JoinAddressOutlivesCall(const llvm::Instruction* join, std::string& destKind,
                                          int depth) const
{
        if (join == nullptr || depth > kMaxRetainDepth) return false;
        // Re-entering an in-progress join is a loop back-edge, not an arm naming local memory:
        // answer it as "no counter-example" so the other arms still decide.
        if (!joinAddressInProgress_.insert(join).second) return true;
        llvm::SmallVector<const llvm::Value*, 4> arms;
        if (const auto* sel = llvm::dyn_cast<llvm::SelectInst>(join))
        {
            arms.push_back(sel->getTrueValue());
            arms.push_back(sel->getFalseValue());
        }
        else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(join))
            for (const llvm::Value* incoming : phi->incoming_values()) arms.push_back(incoming);
        bool proven = false;
        bool sameKind = true;
        bool hasNonOutlivingArm = false;
        std::string firstKind;
        for (const llvm::Value* arm : arms)
        {
            std::string armKind;
            if (!MemoryOutlivesCall(arm, armKind, depth + 1))
            {
                hasNonOutlivingArm = true;
                continue;
            }
            if (armKind.empty())
            {
                hasNonOutlivingArm = true;                  // no concrete proof for this arm
                continue;
            }
            proven = true;
            if (firstKind.empty()) firstKind = armKind;
            else if (armKind != firstKind) sameKind = false;
        }
        joinAddressInProgress_.erase(join);
        if (!proven || firstKind.empty()) return false;
        if (!sameKind) outlivingMemoryArg_ = nullptr;
        destKind = sameKind && !hasNonOutlivingArm ? firstKind
            : !hasNonOutlivingArm
                ? "memory that outlives the call on every arm of a join"
                : "memory that may outlive the call on at least one arm of a join";
        return true;
    }

bool LLVMBackend::SlotHoldsOutlivingPointer(const llvm::Value* ptr, std::string& destKind,
                                            int depth) const
{
        const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(ptr);
        if (slot == nullptr || depth > kMaxRetainDepth || !AllocaIsLoadStoreOnly(slot)) return false;
        for (const llvm::User* u : slot->users())
        {
            const auto* st = llvm::dyn_cast<llvm::StoreInst>(u);
            if (st == nullptr || st->getPointerOperand() != slot) continue;
            const llvm::Value* sv = st->getValueOperand();
            if (const auto* arg = llvm::dyn_cast<llvm::Argument>(sv);
                arg != nullptr && arg != InPlaceCtorSretArg(arg->getParent()))
            {
                destKind = std::format("memory the caller supplied through {}",
                    DescribeCalleeParameter(arg->getParent(), arg->getArgNo()));
                outlivingMemoryArg_ = arg;
                return true;
            }
            if (llvm::isa<llvm::GlobalVariable>(sv))
            {
                destKind = "a global";
                outlivingMemoryArg_ = nullptr;
                return true;
            }
            if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(sv))
                if (MemoryOutlivesCall(ld->getPointerOperand(), destKind, depth + 1)) return true;
            // `Node** p = c > 0 ? &g : &g2;` parks the join in this slot; judge it by its arms.
            if (llvm::isa<llvm::SelectInst>(sv) || llvm::isa<llvm::PHINode>(sv))
                if (JoinAddressOutlivesCall(llvm::cast<llvm::Instruction>(sv), destKind, depth + 1))
                    return true;
        }
        return false;
    }

bool LLVMBackend::ParameterProvablyRetainsArgument(const llvm::Function* fn, unsigned argIndex,
                                                   std::string& destKind, int depth,
                                                   bool ignoreLocalKeepers)
{
        if (fn == nullptr || argIndex >= fn->arg_size() || depth > kMaxRetainDepth) return false;
        // A vararg index past the declared parameters never lands on a named parameter, and the
        // arity test above already rejected it - printf-family callees therefore always accept.
        if (!FunctionBodyIsReadable(fn)) return false;
        auto key = std::make_pair(fn, argIndex);
        if (!provableRetainsInProgress_.insert(key).second) return false;   // cycle: no proof
        bool proven = OwningPtrProvablyEscapes(fn->getArg(argIndex), destKind, depth, ignoreLocalKeepers);
        provableRetainsInProgress_.erase(key);
        return proven;
    }

bool LLVMBackend::KeeperDiesWithFrame(const llvm::Value* object, int depth)
{
        if (object == nullptr || depth > kMaxRetainDepth) return false;
        object = llvm::getUnderlyingObject(object);
        if (llvm::isa<llvm::AllocaInst>(object)) return true;
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(object))
        {
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            if (slot == nullptr || !AllocaIsLoadStoreOnly(slot)) return false;
            bool stored = false;
            for (const llvm::User* u : slot->users())
            {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(u);
                if (store == nullptr || llvm::isa<llvm::ConstantPointerNull>(store->getValueOperand())) continue;
                if (!KeeperDiesWithFrame(store->getValueOperand(), depth + 1)) return false;
                stored = true;
            }
            return stored;
        }
        const auto* call = llvm::dyn_cast<llvm::CallBase>(object);
        if (call == nullptr || call->arg_size() == 0) return false;
        // The owner frees its object when the frame ends.
        const llvm::Function* callee = call->getCalledFunction();
        if (const auto* owner = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0)))
        {
            const auto* ownerType = llvm::dyn_cast<llvm::StructType>(owner->getAllocatedType());
            if (call->hasMetadata("cflat.core-unique.raw-read")
                || (callee != nullptr && callee->getName().starts_with("_operator->$") && ownerType != nullptr
                    && ownerType->hasName() && ownerType->getName().starts_with("unique$")))
                return true;
        }
        if (callee == nullptr || !callee->getName().starts_with("_operator new$")) return false;
        std::string escapeKind;
        const bool leaves = OwningPtrProvablyEscapes(call, escapeKind, depth + 1, true);
        // `return s;` hands the object out as well.
        return !leaves && llvm::none_of(call->users(), [&](const llvm::User* u) {
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(u);
            const auto* slot = store != nullptr ? llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand()) : nullptr;
            return llvm::isa<llvm::ReturnInst>(u) || (slot != nullptr && llvm::any_of(slot->users(), [](const llvm::User* s) {
                return llvm::isa<llvm::LoadInst>(s) && llvm::any_of(s->users(), [](const llvm::User* r) {
                    return llvm::isa<llvm::ReturnInst>(r); }); }));
        });
    }

bool LLVMBackend::OwningPtrProvablyEscapes(const llvm::Value* root, std::string& destKind, int depth,
                                           bool ignoreLocalKeepers)
{
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        // A caller must learn EVERY keeper: `this.h = p; gk = p;` is kept by the global even if `this` is a local.
        const llvm::Argument* keptBy = nullptr;
        std::string keptKind;
        auto settles = [&]() {
            if (!ignoreLocalKeepers || outlivingMemoryArg_ == nullptr) return true;
            if (keptBy == nullptr) { keptBy = outlivingMemoryArg_; keptKind = destKind; return false; }
            if (keptBy == outlivingMemoryArg_) return false;
            outlivingMemoryArg_ = nullptr;
            return true;
        };
        auto finish = [&]() {
            if (keptBy == nullptr) return false;
            outlivingMemoryArg_ = keptBy;
            destKind = keptKind;
            return true;
        };
        visited.insert(root);
        work.push_back(root);
        while (!work.empty())
        {
            if (visited.size() > kMaxRetainUses) return finish();   // gave up: no further proof
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) continue;
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    // Writing THROUGH the tracked pointer stores something else; only the
                    // tracked value landing in memory can prove the escape.
                    if (st->getValueOperand() != v) continue;
                    const llvm::Value* dest = st->getPointerOperand();
                    if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(dest))
                    {
                        if (visited.insert(slot).second) work.push_back(slot);
                        continue;
                    }
                    if (MemoryOutlivesCall(dest, destKind, 0) && settles()) return true;
                    continue;
                }
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    // Only follow a read back out of a slot this walk PARKED the value in, and
                    // only while nothing else was ever stored there - otherwise a later
                    // `p = other` would be blamed on the parameter.
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(v);
                    if (slot == nullptr) continue;
                    bool onlyTracked = true;
                    for (const llvm::User* su : slot->users())
                        if (const auto* s2 = llvm::dyn_cast<llvm::StoreInst>(su);
                            s2 != nullptr && s2->getPointerOperand() == slot
                            && !visited.contains(s2->getValueOperand())) onlyTracked = false;
                    if (onlyTracked && visited.insert(ld).second) work.push_back(ld);
                    continue;
                }
                // A return is ParameterMayReachReturn's answer, not a store proof: no destKind.
                if (llvm::isa<llvm::ReturnInst>(inst)) continue;
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr) continue;                 // indirect / virtual: no proof
                    if (CallIsPointerOpaqueIntrinsic(callee)) continue;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                        if (call->getArgOperand(i) == v
                            && ParameterProvablyRetainsArgument(callee, i, destKind, depth + 1, ignoreLocalKeepers))
                        {
                            const llvm::Argument* keeper = outlivingMemoryArg_;
                            if (!ignoreLocalKeepers || keeper == nullptr || keeper->getParent() != callee
                                || keeper->getArgNo() >= call->arg_size())
                                return true;
                            // `l.add(p)` keeps p only as long as l lives: name l's own storage in this frame.
                            const llvm::Value* object = llvm::getUnderlyingObject(call->getArgOperand(keeper->getArgNo()));
                            if (KeeperDiesWithFrame(object, depth + 1)) continue;
                            std::string keeperKind;
                            if (!MemoryOutlivesCall(object, keeperKind, 0)) outlivingMemoryArg_ = nullptr;
                            if (settles()) return true;
                        }
                    continue;
                }
                if (const auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(inst))
                {
                    if (insert->getInsertedValueOperand() == v
                        || insert->getAggregateOperand() == v)
                        if (visited.insert(insert).second) work.push_back(insert);
                    continue;
                }
                if (const auto* ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(inst))
                {
                    if (ptrToInt->getPointerOperand() == v
                        && visited.insert(ptrToInt).second) work.push_back(ptrToInt);
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    if (visited.insert(inst).second) work.push_back(inst);
                    continue;
                }
                continue;   // return, ptrtoint, anything unmodelled: no proof, so accept
            }
        }
        return finish();
    }

bool LLVMBackend::ParameterMayReachReturn(const llvm::Function* fn, unsigned argIndex, int depth,
                                          ReturnReachLeaves* leaves)
{
        if (fn == nullptr || argIndex >= fn->arg_size()) return false;
        if (depth > kMaxRetainDepth)
        {
            if (leaves != nullptr) leaves->Unresolved = true;
            return false;
        }
        if (fn->getReturnType()->isVoidTy() && InPlaceCtorSretArg(fn) == nullptr) return false;
        // A body still to come (declared later in the file, or the function being emitted) cannot
        // be read yet: record it, and let the end-of-module resolve answer once it is complete.
        if (leaves != nullptr && TypeHoldsPointer(fn->getReturnType()) && !FunctionBodyIsComplete(fn))
        {
            if (fn->hasName()) leaves->Edges.push_back({ fn->getName().str(), argIndex });
            else leaves->Unresolved = true;
            return false;
        }
        if (!FunctionBodyIsReadable(fn)) return false;
        auto key = std::make_pair(fn, argIndex);
        if (!mayReachReturnInProgress_.insert(key).second) return false;   // cycle: no proof
        bool reaches = ValueMayReachReturn(fn->getArg(argIndex), depth, false, nullptr, leaves);
        mayReachReturnInProgress_.erase(key);
        return reaches;
    }

std::optional<unsigned> LLVMBackend::CFlatParameterLLVMIndex(const FunctionSymbol& sym,
                                                              unsigned paramIndex) const
{
        if (sym.Function == nullptr || paramIndex >= sym.Parameters.size()) return std::nullopt;
        size_t expanded = 0;
        for (const auto& param : sym.Parameters)
            expanded += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        unsigned llvmIndex = sym.IsMethod && sym.Function->arg_size() == expanded + 1 ? 1u : 0u;
        for (unsigned i = 0; i < paramIndex; ++i)
            llvmIndex += ParameterCarriesRawArrayCount(sym.Parameters[i]) ? 2u : 1u;
        if (llvmIndex >= sym.Function->arg_size()) return std::nullopt;
        return llvmIndex;
    }

bool LLVMBackend::ParameterMayReachBorrowingContainerSink(const llvm::Function* fn,
                                                           unsigned argIndex, int depth)
{
        return BorrowingContainerSinkSummaryForParameter(fn, argIndex, depth).ReachesSink();
    }

LLVMBackend::BorrowingContainerSinkSummary
LLVMBackend::BorrowingContainerSinkSummaryForParameter(const llvm::Function* fn,
        unsigned argIndex, int depth)
{
        if (fn == nullptr || argIndex >= fn->arg_size()) return {};
        if (depth > kMaxBorrowingSinkDepth)
        {
            BorrowingContainerSinkSummary capped;
            capped.UnresolvedCallee = true;
            capped.BudgetExhausted = true;
            return capped;
        }
        if (auto it = borrowingSinkMemo_.find({ fn, argIndex }); it != borrowingSinkMemo_.end())
            return it->second;
        if (!FunctionBodyIsReadable(fn)) return {};
        auto key = std::make_pair(fn, argIndex);
        if (!borrowingSinkInProgress_.insert(key).second)
        {
            BorrowingContainerSinkSummary cycle;
            cycle.UnresolvedCallee = true;
            return cycle;
        }

        BorrowingContainerSinkSummary summary;
        ValueMayReachBorrowingContainerSink(fn, fn->getArg(argIndex), depth, summary);
        borrowingSinkInProgress_.erase(key);
        if (!summary.UnresolvedCallee) borrowingSinkMemo_.emplace(key, summary);
        return summary;
    }

void LLVMBackend::AddBorrowingContainerSinkDestination(const llvm::Function* fn,
        const llvm::Value* ptr, unsigned depth, BorrowingContainerSinkSummary& summary) const
{
        if (fn == nullptr || ptr == nullptr) return;
        // Out of call budget with an outliving destination: fail closed (T522 policy).
        if (depth > kMaxBorrowingSinkDepth)
        {
            summary.BudgetExhausted = true;
            return;
        }
        // `depth` is the helper-call distance that gets recorded; the local load/store provenance
        // walk is bounded by visitedSlots and is never charged as call distance.
        const unsigned originDepth = depth;
        llvm::SmallPtrSet<const llvm::AllocaInst*, 8> visitedSlots;
        std::function<bool(const llvm::Value*)> addPointerOrigin;
        std::function<bool(const llvm::Value*)> addSlotOrigins;
        auto addGlobal = [&]() {
            if (!summary.GlobalDepth || originDepth < *summary.GlobalDepth)
                summary.GlobalDepth = originDepth;
            return true;
        };
        auto addArgument = [&](const llvm::Argument* arg) {
            // Receivers and explicit pointer parameters both map to the caller's argument, so a
            // forwarding helper re-asks whether that argument outlives the call (R16).
            if (arg->getParent() != fn)
            {
                summary.UnmappedOutlivingDestination = true;
                return true;
            }
            auto [it, inserted] = summary.ArgumentDepths.emplace(arg->getArgNo(), originDepth);
            if (!inserted && originDepth < it->second) it->second = originDepth;
            return true;
        };
        addPointerOrigin = [&](const llvm::Value* value) {
            if (value == nullptr) return false;
            const llvm::Value* obj = llvm::getUnderlyingObject(value);
            if (llvm::isa<llvm::GlobalVariable>(obj)) return addGlobal();
            if (const auto* arg = llvm::dyn_cast<llvm::Argument>(obj))
                return addArgument(arg);
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(obj))
                return addSlotOrigins(load->getPointerOperand());
            if (llvm::isa<llvm::SelectInst>(obj) || llvm::isa<llvm::PHINode>(obj))
            {
                std::string destKind;
                if (MemoryOutlivesCall(value, destKind, 0))
                    summary.UnmappedOutlivingDestination = true;
                return summary.UnmappedOutlivingDestination;
            }
            return false;
        };
        addSlotOrigins = [&](const llvm::Value* value) {
            const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(value);
            if (slot == nullptr || !AllocaIsLoadStoreOnly(slot)) return false;
            if (!visitedSlots.insert(slot).second) return false;
            bool found = false;
            for (const llvm::User* user : slot->users())
            {
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                if (store == nullptr || store->getPointerOperand() != slot) continue;
                found |= addPointerOrigin(store->getValueOperand());
            }
            return found;
        };

        std::string destKind;
        if (MemoryOutlivesCall(ptr, destKind, 0)) addPointerOrigin(ptr);
    }

const llvm::Function* LLVMBackend::FunctionPointerTargetFromValue(const llvm::Value* value,
        int depth, const llvm::DominatorTree* dominatorTree) const
{
        if (value == nullptr || depth > kMaxRetainDepth) return nullptr;
        if (const auto* fn = llvm::dyn_cast<llvm::Function>(value)) return fn;
        if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
            return FunctionPointerTargetFromValue(cast->getOperand(0), depth + 1, dominatorTree);
        if (const auto* expr = llvm::dyn_cast<llvm::ConstantExpr>(value))
            if (expr->isCast())
                return FunctionPointerTargetFromValue(expr->getOperand(0), depth + 1, dominatorTree);
        if (const auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value))
        {
            const auto indices = insert->getIndices();
            if (indices.empty()) return nullptr;
            return FunctionPointerTargetFromValue(indices.front() == 0
                ? insert->getInsertedValueOperand() : insert->getAggregateOperand(),
                depth + 1, dominatorTree);
        }
        if (const auto* closure = llvm::dyn_cast<llvm::ConstantStruct>(value))
        {
            if (closure->getNumOperands() == 0) return nullptr;
            return FunctionPointerTargetFromValue(closure->getOperand(0), depth + 1, dominatorTree);
        }
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            return FunctionPointerTargetFromLocal(load->getPointerOperand(), depth + 1, dominatorTree);
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value))
        {
            const llvm::Function* factory = call->getCalledFunction();
            if (factory == nullptr || factory->isDeclaration() || !FunctionBodyIsComplete(factory))
                return nullptr;
            const llvm::Function* target = nullptr;
            for (const llvm::BasicBlock& block : *factory)
            {
                const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
                if (ret == nullptr || ret->getReturnValue() == nullptr) continue;
                const llvm::Function* returned = FunctionPointerTargetFromValue(
                    ret->getReturnValue(), depth + 1);
                if (returned == nullptr || (target != nullptr && target != returned)) return nullptr;
                target = returned;
            }
            return target;
        }
        return nullptr;
    }

bool LLVMBackend::FunctionPointerStorageDtorCall(const llvm::CallBase* call,
        const llvm::AllocaInst* slot, const llvm::Function* closureDtor) const
{
        if (slot == nullptr || call == nullptr
            || slot->getAllocatedType() != GetClosureFatPtrType()) return false;
        return closureDtor != nullptr && call->getCalledFunction() == closureDtor
            && call->arg_size() == 1 && call->getArgOperand(0) == slot;
}

bool LLVMBackend::FunctionPointerStorageIsLoadStoreOnly(const llvm::AllocaInst* slot,
        const llvm::Function* closureDtor) const
{
        if (slot == nullptr) return false;
        for (const llvm::User* user : slot->users())
        {
            if (llvm::isa<llvm::LoadInst>(user)) continue;
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                if (store->getPointerOperand() == slot) continue;
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user))
            {
                const llvm::Function* function = call->getCalledFunction();
                if (function != nullptr && (function->getName().starts_with("llvm.dbg.")
                    || function->getName().starts_with("llvm.lifetime."))) continue;
                if (FunctionPointerStorageDtorCall(call, slot, closureDtor)) continue;
            }
            return false;
        }
        return true;
}

const llvm::Function* LLVMBackend::FunctionPointerTargetFromLocal(const llvm::Value* storage,
        int depth, const llvm::DominatorTree* dominatorTree) const
{
        const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage);
        const auto closure = dataStructures.find("__closure_fat_ptr");
        const llvm::Function* closureDtor = closure != dataStructures.end()
            ? closure->second.Destructor : nullptr;
        if (slot == nullptr || depth > kMaxRetainDepth
            || !FunctionPointerStorageIsLoadStoreOnly(slot, closureDtor)
            || slot->getFunction() == nullptr) return nullptr;
        const llvm::StoreInst* targetStore = nullptr;
        std::vector<const llvm::LoadInst*> loads;
        for (const llvm::User* user : slot->users())
        {
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (store->getPointerOperand() != slot || targetStore != nullptr) return nullptr;
                targetStore = store;
            }
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                if (load->getPointerOperand() != slot) return nullptr;
                loads.push_back(load);
            }
        }
        if (targetStore == nullptr || loads.empty()) return nullptr;
        const llvm::Function* target = FunctionPointerTargetFromValue(
            targetStore->getValueOperand(), depth + 1, dominatorTree);
        if (target == nullptr) return nullptr;
        if (dominatorTree != nullptr
            && !std::all_of(loads.begin(), loads.end(), [&](const llvm::LoadInst* load) {
                return dominatorTree->dominates(targetStore, load);
            })) return nullptr;
        return target;
    }

const llvm::Function* LLVMBackend::FunctionPointerTargetFromStorage(const llvm::Value* storage) const
{
        if (llvm::isa_and_nonnull<llvm::AllocaInst>(storage))
            return FunctionPointerTargetFromLocal(storage);
        const auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage);
        // A dynamic global's zero placeholder names no target.
        if (global == nullptr || !global->hasInitializer() || global->getMetadata(kDynamicInitMetadata) != nullptr)
            return nullptr;
        for (const llvm::User* user : global->materialized_users())
        {
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(user);
            if (load == nullptr || load->getPointerOperand() != global) return nullptr;
        }

        const llvm::Constant* code = global->getInitializer();
        if (const auto* closure = llvm::dyn_cast<llvm::ConstantStruct>(code))
        {
            if (closure->getNumOperands() == 0) return nullptr;
            code = closure->getOperand(0);
        }
        else if (code->getType()->isStructTy()) return nullptr;
        if (const auto* function = llvm::dyn_cast<llvm::Function>(code)) return function;
        if (llvm::isa<llvm::ConstantExpr>(code))
            return FunctionPointerTargetFromValue(code);
        return nullptr;
    }

std::vector<const llvm::Function*> LLVMBackend::FunctionPointerTargetsFromStorage(
        const llvm::Value* storage, bool& complete) const
{
        std::vector<const llvm::Function*> targets;
        complete = true;
        auto addTarget = [&](const llvm::Value* value) {
            const llvm::Function* target = FunctionPointerTargetFromValue(value);
            if (target == nullptr)
            {
                complete = false;
                return;
            }
            if (std::find(targets.begin(), targets.end(), target) == targets.end())
                targets.push_back(target);
        };

        if (const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage))
        {
            const auto closure = dataStructures.find("__closure_fat_ptr");
            const llvm::Function* closureDtor = closure != dataStructures.end()
                ? closure->second.Destructor : nullptr;
            if (!FunctionPointerStorageIsLoadStoreOnly(slot, closureDtor)
                || slot->getFunction() == nullptr)
            {
                complete = false;
                return targets;
            }
            size_t stores = 0;
            size_t loads = 0;
            for (const llvm::User* user : slot->users())
            {
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                {
                    if (store->getPointerOperand() != slot)
                    {
                        complete = false;
                        continue;
                    }
                    ++stores;
                    addTarget(store->getValueOperand());
                }
                else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                {
                    if (load->getPointerOperand() != slot) complete = false;
                    else ++loads;
                }
                else if (FunctionPointerStorageDtorCall(
                    llvm::dyn_cast<llvm::CallBase>(user), slot, closureDtor))
                    continue;
                else
                    complete = false;
            }
            if (stores == 0 || loads == 0) complete = false;
            return targets;
        }

        const auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage);
        // Imported C code is an opaque store site even when this module has the initializer.
        if (global == nullptr || !global->hasInitializer()
            || cGlobalSymbols_.contains(global->getName().str())
            || cxxHeaderGlobalSymbols_.contains(global->getName().str()))
        {
            complete = false;
            return targets;
        }
        addTarget(global->getInitializer());
        size_t loads = 0;
        for (const llvm::User* user : global->materialized_users())
        {
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                if (load->getPointerOperand() != global) complete = false;
                else ++loads;
            }
            else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (store->getPointerOperand() != global)
                {
                    complete = false;
                    continue;
                }
                addTarget(store->getValueOperand());
            }
            else
                complete = false;
        }
        if (loads == 0) complete = false;
        return targets;
    }

const llvm::Function* LLVMBackend::FunctionPointerNonRetainingTargetFromStorage(
        const llvm::Value* storage, llvm::ArrayRef<llvm::Value*> args,
        const std::vector<TypeAndValue>& params, const std::vector<bool>& owningTempArgs)
    {
        bool complete = false;
        const auto targets = FunctionPointerTargetsFromStorage(storage, complete);
        if (!complete || targets.empty()) return nullptr;

        for (const llvm::Function* target : targets)
        {
            if (target == nullptr || target->isDeclaration() || !FunctionBodyIsComplete(target))
                return nullptr;
            const FunctionSymbol* targetSymbol = FindSymbolForFunction(target);
            if (targetSymbol == nullptr || targetSymbol->IsCxx || targetSymbol->IsCInteropDeclaration
                || (targetSymbol->External && !targetSymbol->HasCFlatBody))
                return nullptr;

            for (size_t i = 0; i < args.size() && i < params.size(); ++i)
            {
                if (i >= owningTempArgs.size() || !owningTempArgs[i]) continue;
                const TypeAndValue& param = params[i];
                const bool signatureSink = param.IsMove || param.IsUnique || param.IsInterfaceSink
                    || (OwningSinkConsumesConcrete(param)
                        && (param.Pointer || IsOwningValueOrClosureType(param.TypeName)));
                if (signatureSink) continue;

                unsigned targetArgIndex = static_cast<unsigned>(i);
                if (i < targetSymbol->Parameters.size())
                {
                    if (const auto mapped = CFlatParameterLLVMIndex(*targetSymbol,
                            static_cast<unsigned>(i)); mapped.has_value())
                        targetArgIndex = *mapped;
                    const TypeAndValue& targetParam = targetSymbol->Parameters[i];
                    const bool targetSink = targetParam.IsMove || targetParam.IsUnique
                        || targetParam.IsInterfaceSink
                        || (OwningSinkConsumesConcrete(targetParam)
                            && (targetParam.Pointer
                                || IsOwningValueOrClosureType(targetParam.TypeName)));
                    if (targetSink) continue;
                }
                if (ParameterRetainsArgument(target, targetArgIndex)) return nullptr;
            }
        }
        return targets.front();
    }

void LLVMBackend::RegisterFunctionValueReleaseGate(llvm::Value* value, const llvm::Value* storage,
                                                   unsigned argIndex, bool keepInDoubt)
{
        if (value == nullptr || storage == nullptr) return;
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "fnval.release.gate");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getInt1(false), gateSlot);
        }
        functionValueReleaseGates_.push_back({ init, storage, argIndex, false, keepInDoubt });
        RegisterOwnedPtrTemp(value, gateSlot);
}

void LLVMBackend::RegisterLentOwnerKeepGate(llvm::Value* lent, const llvm::Value* storage, unsigned argIndex)
{
        // Walk the box and the upcast back to the read of the temporary owner's slot.
        llvm::Value* read = lent;
        while (read != nullptr)
            if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(read)) read = insert->getInsertedValueOperand();
            else if (auto* call = llvm::dyn_cast<llvm::CallBase>(read);
                call != nullptr && !call->hasMetadata("cflat.core-unique.raw-read") && call->arg_size() == 1
                    && call->getArgOperand(0)->getType() == call->getType())
                read = call->getArgOperand(0);
            else break;
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(read);
        if (storage == nullptr || call == nullptr || !call->hasMetadata("cflat.core-unique.raw-read")) return;
        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0));
        if (slot == nullptr || FindVariableByStorage(slot) != nullptr) return;
        auto* gateSlot = AllocaAtEntry(builder->getInt1Ty(), nullptr, "fnval.keep.gate");
        llvm::StoreInst* init = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            builder->SetInsertPoint(gateSlot->getParent(), std::next(gateSlot->getIterator()));
            init = builder->CreateStore(builder->getTrue(), gateSlot);
        }
        functionValueReleaseGates_.push_back({ init, storage, argIndex, true });
        // A kept object leaves its slot, so the owner's destructor finds nothing to free.
        llvm::Type* ownerType = slot->getAllocatedType();
        auto* owner = builder->CreateLoad(ownerType, slot);
        builder->CreateStore(builder->CreateSelect(builder->CreateLoad(builder->getInt1Ty(), gateSlot), owner,
            llvm::Constant::getNullValue(ownerType)), slot);
}

bool LLVMBackend::FunctionValueTargetKeeps(const llvm::Function* target, const FunctionValueReleaseGate& gate)
{
        if (target == nullptr || target->isDeclaration() || !FunctionBodyIsComplete(target)) return false;
        const FunctionSymbol* symbol = FindSymbolForFunction(target);
        const auto mapped = symbol != nullptr ? CFlatParameterLLVMIndex(*symbol, gate.ArgIndex) : std::nullopt;
        std::string destKind;
        if (!mapped.has_value()) return gate.KeepInDoubt;
        return gate.KeepInDoubt ? ParameterRetainsArgument(target, *mapped)
                                : ParameterProvablyRetainsArgument(target, *mapped, destKind, 0, true);
}

void LLVMBackend::ResolveFunctionValueReleaseGates()
{
        // Module end: the target set now holds every store, including those emitted after the call
        // (a later loop iteration, a later function). Any target that is not a complete body with a
        // non-sink parameter at the argument keeps the leak.
        for (const auto& gate : functionValueReleaseGates_)
        {
            auto* init = llvm::dyn_cast_or_null<llvm::StoreInst>(gate.Init);
            if (init == nullptr) continue;
            bool complete = false;
            const auto targets = FunctionPointerTargetsFromStorage(gate.Storage, complete);
            // A temporary owner frees its object unless a known target keeps it.
            if (gate.OwnerTemp)
            {
                if (llvm::any_of(targets, [&](const llvm::Function* target) {
                        return FunctionValueTargetKeeps(target, gate); }))
                    init->setOperand(0, llvm::ConstantInt::getFalse(init->getContext()));
                continue;
            }
            if (!complete || targets.empty()) continue;
            bool takesNoSink = true;
            for (const llvm::Function* target : targets)
            {
                if (target == nullptr || target->isDeclaration() || !FunctionBodyIsComplete(target))
                { takesNoSink = false; break; }
                const FunctionSymbol* targetSymbol = FindSymbolForFunction(target);
                if (targetSymbol == nullptr) { takesNoSink = false; break; }
                // A target that keeps the argument still uses the object after the call.
                if (FunctionValueTargetKeeps(target, gate)) { takesNoSink = false; break; }
                if (gate.ArgIndex >= targetSymbol->Parameters.size()) continue;
                const TypeAndValue& targetParam = targetSymbol->Parameters[gate.ArgIndex];
                if (targetParam.IsMove || targetParam.IsUnique || targetParam.IsInterfaceSink
                    || (OwningSinkConsumesConcrete(targetParam)
                        && (targetParam.Pointer || IsOwningValueOrClosureType(targetParam.TypeName))))
                { takesNoSink = false; break; }
            }
            if (takesNoSink) init->setOperand(0, llvm::ConstantInt::getTrue(init->getContext()));
        }
        functionValueReleaseGates_.clear();
}

void LLVMBackend::ResolveFunctionPointerTargetSets()
{
        // Every body is emitted now: forget the answers given while an implementor was still missing.
        if (!deferredCallReleaseGates_.empty() || !functionValueReleaseGates_.empty())
        {
            paramRetainsMemo_.clear();
            paramRetainsPastCallMemo_.clear();
        }
        ResolveDeferredCallReleaseGates();
        ResolveFunctionValueReleaseGates();
        for (auto& pending : deferredFunctionPointerTargetCalls_)
        {
            pending.Refuse = false;
            bool complete = false;
            const auto targets = FunctionPointerTargetsFromStorage(pending.Storage, complete);
            if (!complete || targets.empty())
            {
                pending.Refuse = true;
                continue;
            }
            if (targets.size() == 1 && targets.front() == pending.InitialTarget)
                continue;

            // A changed target set is safe for this release path only when every target is
            // complete and proves that it does not retain any temporary argument. Mixed or
            // retaining target sets need a per-target release merge and fail closed here.
            for (const llvm::Function* target : targets)
            {
                if (target == nullptr || target->isDeclaration()
                    || !FunctionBodyIsComplete(target))
                {
                    pending.Refuse = true;
                    break;
                }
                const FunctionSymbol* targetSymbol = FindSymbolForFunction(target);
                for (size_t i = 0; i < pending.Args.size() && i < pending.Params.size(); ++i)
                {
                    if (i >= pending.OwningTempArgs.size() || !pending.OwningTempArgs[i]) continue;
                    const TypeAndValue& param = pending.Params[i];
                    const bool signatureSink = param.IsMove || param.IsUnique || param.IsInterfaceSink
                        || (OwningSinkConsumesConcrete(param)
                            && (param.Pointer || IsOwningValueOrClosureType(param.TypeName)));
                    if (signatureSink) continue;

                    unsigned targetArgIndex = static_cast<unsigned>(i);
                    if (targetSymbol != nullptr && i < targetSymbol->Parameters.size())
                    {
                        if (const auto mapped = CFlatParameterLLVMIndex(*targetSymbol,
                                static_cast<unsigned>(i)); mapped.has_value())
                            targetArgIndex = *mapped;
                        const TypeAndValue& targetParam = targetSymbol->Parameters[i];
                        const bool targetSink = targetParam.IsMove || targetParam.IsUnique
                            || targetParam.IsInterfaceSink
                            || (OwningSinkConsumesConcrete(targetParam)
                                && (targetParam.Pointer
                                    || IsOwningValueOrClosureType(targetParam.TypeName)));
                        if (targetSink) continue;
                    }
                    if (ParameterRetainsArgument(target, targetArgIndex))
                    {
                        pending.Refuse = true;
                        break;
                    }
                }
                if (pending.Refuse) break;
            }
        }
    }

bool LLVMBackend::FunctionPointerLocalHasSingleNamedTarget(const llvm::Function* caller,
        const llvm::Value* storage, const llvm::Function* target,
        const llvm::DominatorTree& dominatorTree) const
{
        const auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(storage);
        if (caller == nullptr || slot == nullptr || slot->getFunction() != caller
            || target == nullptr) return false;

        std::function<bool(const llvm::Value*, llvm::SmallPtrSetImpl<const llvm::Value*>&)> onlyCalls =
            [&](const llvm::Value* value, llvm::SmallPtrSetImpl<const llvm::Value*>& visited) {
                if (value == nullptr || !visited.insert(value).second) return value != nullptr;
                for (const llvm::User* user : value->users())
                {
                    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user))
                    {
                        if (call->getCalledOperand() != value) return false;
                        continue;
                    }
                    if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(user))
                    {
                        if (!onlyCalls(cast, visited)) return false;
                        continue;
                    }
                    if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(user))
                    {
                        const auto indices = extract->getIndices();
                        if (indices.empty() || indices.front() != 0
                            || !onlyCalls(extract, visited)) return false;
                        continue;
                    }
                    return false;
                }
                return true;
            };

        size_t stores = 0;
        const llvm::StoreInst* targetStore = nullptr;
        std::vector<const llvm::LoadInst*> loads;
        for (const llvm::User* user : slot->users())
        {
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (store->getPointerOperand() != slot
                    || FunctionPointerTargetFromValue(store->getValueOperand(), 0,
                                                       &dominatorTree) != target)
                    return false;
                ++stores;
                targetStore = store;
                continue;
            }
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                if (load->getPointerOperand() != slot) return false;
                llvm::SmallPtrSet<const llvm::Value*, 16> visited;
                if (!onlyCalls(load, visited)) return false;
                loads.push_back(load);
                continue;
            }
            return false;
        }
        if (stores != 1 || loads.empty()) return false;
        return std::all_of(loads.begin(), loads.end(), [&](const llvm::LoadInst* load) {
            return dominatorTree.dominates(targetStore, load);
        });
    }

void LLVMBackend::RecordOwningLocalFunctionPointerArg(const std::string& functionName,
        const std::string& parameterName, unsigned paramIndex, const NamedVariable& arg,
        const llvm::Function* target, const llvm::Value* storage)
{
        if (!IsProvenOwningNamedLocal(arg) || currentFunction == nullptr
            || FunctionPointerTargetFromLocal(storage) != target) return;
        owningLocalBorrowingHelperArgs_.push_back({
            target, paramIndex, functionName, parameterName, arg.CallerName,
            sourceFileName, currentLine, currentColumn, currentFunction, storage, target,
            !expectedError.empty() && expectedError != fileScopeExpectedError_
                ? activeExpectScope_ : 0 });
    }

bool LLVMBackend::ValueMayReachBorrowingContainerSink(const llvm::Function* fn,
        const llvm::Value* root, int depth, BorrowingContainerSinkSummary& summary)
{
        if (fn == nullptr || root == nullptr) return false;
        if (depth > kMaxBorrowingSinkDepth)
        {
            summary.UnresolvedCallee = true;
            summary.BudgetExhausted = true;
            return true;
        }
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        visited.insert(root);
        work.push_back(root);
        // No use-count cap: `visited` makes the walk finite, and a wide read-only body must not
        // be mistaken for an unproven sink. Only helper-call depth can exhaust the budget.
        while (!work.empty())
        {
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) continue;
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const FunctionSymbol* sym = FindSymbolForFunction(call->getCalledFunction());
                    if (sym != nullptr && sym->IsMethod && !sym->Parameters.empty())
                    {
                        const unsigned sinkParam = (unsigned)sym->Parameters.size() - 1;
                        auto sinkArg = CFlatParameterLLVMIndex(*sym, sinkParam);
                        if (sinkArg.has_value()
                            && IsBorrowingContainerElementSink(sym->SourceName, sym->Parameters,
                                                               sinkParam, sym->IsMethod)
                            && *sinkArg < call->arg_size()
                            && call->getArgOperand(*sinkArg) == v
                            && call->arg_size() > 0)
                        {
                            std::string destKind;
                            if (MemoryOutlivesCall(call->getArgOperand(0), destKind, 0))
                                AddBorrowingContainerSinkDestination(fn,
                                    call->getArgOperand(0), 0, summary);
                        }
                    }

                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee != nullptr && !callee->isDeclaration())
                    {
                        if (!FunctionBodyIsComplete(callee))
                        {
                            summary.UnresolvedCallee = true;
                            continue;
                        }
                        for (unsigned arg = 0; arg < call->arg_size(); ++arg)
                        {
                            if (call->getArgOperand(arg) != v) continue;
                            auto calleeSummary = BorrowingContainerSinkSummaryForParameter(
                                callee, arg, depth + 1);
                            summary.UnresolvedCallee |= calleeSummary.UnresolvedCallee;
                            summary.BudgetExhausted |= calleeSummary.BudgetExhausted;
                            auto addGlobal = [&](unsigned sinkDepth) {
                                unsigned totalDepth = 1u + sinkDepth;
                                if (static_cast<unsigned>(depth) + totalDepth
                                    > static_cast<unsigned>(kMaxBorrowingSinkDepth))
                                {
                                    summary.UnresolvedCallee = true;
                                    summary.BudgetExhausted = true;
                                    return;
                                }
                                if (!summary.GlobalDepth || totalDepth < *summary.GlobalDepth)
                                    summary.GlobalDepth = totalDepth;
                            };
                            if (calleeSummary.GlobalDepth) addGlobal(*calleeSummary.GlobalDepth);
                            for (const auto& [destinationArg, sinkDepth] : calleeSummary.ArgumentDepths)
                            {
                                unsigned totalDepth = 1u + sinkDepth;
                                if (static_cast<unsigned>(depth) + totalDepth
                                        > static_cast<unsigned>(kMaxBorrowingSinkDepth)
                                    || destinationArg >= call->arg_size())
                                {
                                    summary.UnresolvedCallee = true;
                                    summary.BudgetExhausted = true;
                                    continue;
                                }
                                AddBorrowingContainerSinkDestination(fn,
                                    call->getArgOperand(destinationArg), totalDepth, summary);
                            }
                        }
                    }
                    continue;
                }
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    if (st->getValueOperand() != v) continue;
                    if (llvm::isa<llvm::AllocaInst>(st->getPointerOperand())
                        && visited.insert(st->getPointerOperand()).second)
                        work.push_back(st->getPointerOperand());
                    continue;
                }
                if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(inst))
                {
                    const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(v);
                    if (slot == nullptr) continue;
                    bool onlyTracked = true;
                    for (const llvm::User* su : slot->users())
                        if (const auto* s2 = llvm::dyn_cast<llvm::StoreInst>(su);
                            s2 != nullptr && s2->getPointerOperand() == slot
                            && !visited.contains(s2->getValueOperand())) onlyTracked = false;
                    if (onlyTracked && visited.insert(ld).second) work.push_back(ld);
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    if (visited.insert(inst).second) work.push_back(inst);
                }
            }
        }
        return summary.ReachesSink();
    }

bool LLVMBackend::ValueMayReachReturn(const llvm::Value* root, int depth,
                                      bool unknownPointerResultMayReach,
                                      const llvm::Value* pendingReturnValue,
                                      ReturnReachLeaves* leaves,
                                      const llvm::Value* releaseSlot)
{
        llvm::SmallPtrSet<const llvm::Value*, 16> visited;
        llvm::SmallVector<const llvm::Value*, 16> work;
        visited.insert(root);
        work.push_back(root);
        while (!work.empty())
        {
            if (visited.size() > kMaxRetainUses)
            {
                if (leaves != nullptr) leaves->Unresolved = true;
                return unknownPointerResultMayReach;
            }
            const llvm::Value* v = work.pop_back_val();
            for (const llvm::User* u : v->users())
            {
                const auto* inst = llvm::dyn_cast<llvm::Instruction>(u);
                if (inst == nullptr) continue;
                if (inst == pendingReturnValue && TypeHoldsPointer(inst->getType()))
                {
                    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                    {
                        const llvm::Function* callee = call->getCalledFunction();
                        for (unsigned i = 0; i < call->arg_size(); ++i)
                        {
                            if (call->getArgOperand(i) != v) continue;
                            if (leaves != nullptr && callee == nullptr)
                                leaves->Edges.push_back({ std::string(), 0 });   // never answered
                            else if (ParameterMayReachReturn(callee, i, depth + 1, leaves)) return true;
                        }
                        // With leaves, a declared callee was recorded as a leaf above.
                        if (unknownPointerResultMayReach
                            && (!callee || (callee->isDeclaration() && leaves == nullptr))) return true;
                    }
                    else return true;
                }
                if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(inst))
                {
                    if (ret->getReturnValue() == v) return true;
                    continue;
                }
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(inst))
                {
                    // Park the tracked value in a stack slot - directly, or into a FIELD of one,
                    // which is how a by-value constructor builds its result before returning it.
                    // Writing THROUGH the tracked pointer stores something else.
                    if (st->getValueOperand() != v) continue;
                    const llvm::Value* obj = llvm::getUnderlyingObject(st->getPointerOperand());
                    if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(obj))
                    {
                        if (slot != releaseSlot && visited.insert(slot).second) work.push_back(slot);
                    }
                    // An in-place ctor's result object IS its return value.
                    else if (obj == InPlaceCtorSretArg(st->getFunction())) return true;
                    // Deferred proof of a callee body: a store to a global, argument or heap may
                    // be read back and returned (`g = p; return g;`), so it counts as reaching.
                    else if (leaves != nullptr && pendingReturnValue == nullptr) return true;
                    continue;
                }
                if (llvm::isa<llvm::LoadInst>(inst))
                {
                    // MAY: read back out of a slot this walk parked the value in, whatever else
                    // was stored there. One path handing the pointer back is enough to dangle.
                    if (!llvm::isa<llvm::AllocaInst>(v)) continue;
                    if (visited.insert(inst).second) work.push_back(inst);
                    continue;
                }
                if (const auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(inst))
                {
                    // A by-value constructor lowers to insertvalue + ret with no store at all.
                    if (iv->getInsertedValueOperand() != v) continue;
                    if (visited.insert(iv).second) work.push_back(iv);
                    continue;
                }
                if (llvm::isa<llvm::ICmpInst>(inst)) continue;
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst))
                {
                    const llvm::Function* callee = call->getCalledFunction();
                    if (callee == nullptr)
                    {
                        // An indirect callee may park the argument in its result or an out-param.
                        // Its LLVM result type can hide the pointer (ABI-coerced {i64, i64}).
                        const bool passedToCallee = std::any_of(call->arg_begin(), call->arg_end(),
                            [&](const llvm::Use& arg) { return arg.get() == v; });
                        if (leaves != nullptr && (passedToCallee || TypeHoldsPointer(call->getType())))
                            leaves->Edges.push_back({ std::string(), 0 });   // never answered
                        else if (unknownPointerResultMayReach && TypeHoldsPointer(call->getType()))
                            return true;
                        continue;
                    }
                    if (CallIsPointerOpaqueIntrinsic(callee)) continue;
                    bool passedTrackedValue = false;
                    for (unsigned i = 0; i < call->arg_size(); ++i)
                        if (call->getArgOperand(i) == v)
                        {
                            passedTrackedValue = true;
                            auto* closureType = GetClosureFatPtrType();
                            if (closureType != nullptr && call->getType() == closureType
                                && IsRegisteredClosureCopyFunction(callee))
                            {
                                if (visited.insert(call).second) work.push_back(call);
                                break;
                            }
                            // No break: a later position of the same argument may still be a leaf.
                            if (ParameterMayReachReturn(callee, i, depth + 1, leaves))
                                if (visited.insert(call).second) work.push_back(call);
                        }
                    if (unknownPointerResultMayReach && passedTrackedValue
                        && (!callee || (callee->isDeclaration() && leaves == nullptr))
                        && TypeHoldsPointer(call->getType())) return true;
                    continue;
                }
                if (llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::BitCastInst>(inst)
                    || llvm::isa<llvm::AddrSpaceCastInst>(inst) || llvm::isa<llvm::PHINode>(inst)
                    || llvm::isa<llvm::SelectInst>(inst))
                {
                    if (visited.insert(inst).second) work.push_back(inst);
                    continue;
                }
                if (unknownPointerResultMayReach) return true;
                continue;
            }
        }
        return false;
    }

bool LLVMBackend::ReturnedValueIsExactlyArgument(const llvm::Value* ret, const llvm::Argument* arg,
                                                 int depth) const
{
        if (ret == nullptr || arg == nullptr || depth > kMaxRetainDepth) return false;
        if (ret == arg) return true;
        if (const auto* bc = llvm::dyn_cast<llvm::CastInst>(ret))
            return (llvm::isa<llvm::BitCastInst>(bc) || llvm::isa<llvm::AddrSpaceCastInst>(bc))
                && ReturnedValueIsExactlyArgument(bc->getOperand(0), arg, depth + 1);
        // The parameter-prologue shape: the argument is parked in a slot nothing else is ever
        // stored into, and read back out for the return.
        if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(ret))
        {
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(ld->getPointerOperand());
            if (slot == nullptr || !AllocaIsLoadStoreOnly(slot)) return false;
            bool sawStore = false;
            for (const llvm::User* u : slot->users())
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(u);
                    st != nullptr && st->getPointerOperand() == slot)
                {
                    if (!ReturnedValueIsExactlyArgument(st->getValueOperand(), arg, depth + 1))
                        return false;
                    sawStore = true;
                }
            return sawStore;
        }
        // A join is the argument only when EVERY arm is: one arm returning something else means
        // the result and the argument are not one object on that path.
        if (const auto* sel = llvm::dyn_cast<llvm::SelectInst>(ret))
            return ReturnedValueIsExactlyArgument(sel->getTrueValue(), arg, depth + 1)
                && ReturnedValueIsExactlyArgument(sel->getFalseValue(), arg, depth + 1);
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(ret))
        {
            if (phi->getNumIncomingValues() == 0) return false;
            for (const llvm::Value* in : phi->incoming_values())
                if (!ReturnedValueIsExactlyArgument(in, arg, depth + 1)) return false;
            return true;
        }
        return false;
    }

bool LLVMBackend::ParameterIsExactlyReturned(const llvm::Function* fn, unsigned argIndex, int depth)
{
        if (fn == nullptr || fn->isVarArg() || argIndex >= fn->arg_size()) return false;
        if (depth > kMaxRetainDepth) return false;
        if (!fn->getReturnType()->isPointerTy()) return false;
        // Unknown-accepts polarity: a callee defined BELOW its call site has no readable body
        // yet, so no proof - the temp keeps leaking rather than being adopted and freed twice.
        if (!FunctionBodyIsComplete(fn)) return false;
        const llvm::Argument* arg = fn->getArg(argIndex);
        if (!arg->getType()->isPointerTy()) return false;
        bool sawReturn = false;
        for (const llvm::BasicBlock& bb : *fn)
            for (const llvm::Instruction& inst : bb)
                if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst))
                {
                    sawReturn = true;
                    if (!ReturnedValueIsExactlyArgument(ret->getReturnValue(), arg, 0)) return false;
                }
        if (!sawReturn) return false;
        // ...and the callee kept no OTHER handle on it. Its own return is not an escape here:
        // that is the aliasing the caller is about to adopt, not a second owner.
        return !ParameterRetainsArgumentPastCall(fn, argIndex, depth);
    }

void LLVMBackend::AdoptLaunderedOwningTempResult(llvm::Value* callResult)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(callResult);
        if (call == nullptr || !call->getType()->isPointerTy()) return;
        const llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr) return;
        if (IsOwningPtrTempValue(call)) return;             // already carries its own ownership
        for (unsigned i = 0; i < call->arg_size(); ++i)
        {
            llvm::Value* argVal = call->getArgOperand(i);
            if (!IsOwningPtrTempValue(argVal)) continue;
            if (!ParameterIsExactlyReturned(callee, i)) continue;
            // Move the ledger entry, never copy it: two live entries for one object are two
            // eligible free sites.
            if (const OwnedReturnReleaseTemp* e = FindOwnedReturnEntry(argVal); e != nullptr)
                PropagateOwnedReturnTemp(argVal, call);
            else if (const OwnedNewTemp* n = FindOwnedNewTemp(argVal); n != nullptr)
                RegisterOwnedNewTemp(call, n->TypeName, n->AllocAlign);
            else continue;
            SuppressCallerRelease(argVal);
            return;
        }
    }

void LLVMBackend::RecordUniqueFieldBorrowReturn(const llvm::Function* fn, bool proves,
                                                const std::string& fieldOwner)
{
        if (fn == nullptr) return;
        auto& entry = uniqueFieldBorrowReturns_[fn];
        // Sticky failure in EITHER order: one non-proving return retires the fact for good, so a
        // proving return seen afterwards cannot re-arm it.
        if (!proves) { entry.Failed = true; return; }
        if (entry.SawProof) return;
        entry.SawProof = true;
        entry.FieldOwner = fieldOwner;
    }

void LLVMBackend::MigrateUniqueFieldBorrowReturn(const llvm::Function* oldFn,
                                                 const llvm::Function* newFn)
{
        if (oldFn == nullptr || newFn == nullptr) return;
        auto it = uniqueFieldBorrowReturns_.find(oldFn);
        if (it == uniqueFieldBorrowReturns_.end()) return;
        uniqueFieldBorrowReturns_[newFn] = it->second;
    }

const LLVMBackend::UniqueFieldBorrowReturn* LLVMBackend::FindUniqueFieldBorrowReturn(
    const llvm::Function* fn) const
{
        if (fn == nullptr) return nullptr;
        auto it = uniqueFieldBorrowReturns_.find(fn);
        if (it == uniqueFieldBorrowReturns_.end()) return nullptr;
        return (it->second.SawProof && !it->second.Failed) ? &it->second : nullptr;
    }

void LLVMBackend::RegisterUniqueFieldBorrowResult(llvm::Value* callResult,
                                                  const UniqueFieldBorrowReturn& info)
{
        if (callResult == nullptr) return;
        uniqueFieldBorrowResults_[callResult] = info;
}

const LLVMBackend::UniqueFieldBorrowReturn* LLVMBackend::FindUniqueFieldBorrowResult(
    const llvm::Value* callResult) const
{
        if (callResult == nullptr) return nullptr;
        auto it = uniqueFieldBorrowResults_.find(callResult);
        return it == uniqueFieldBorrowResults_.end() ? nullptr : &it->second;
    }

std::string LLVMBackend::DescribeUniqueFieldAccess(const NamedVariable& nv)
{
        std::string field = nv.FieldName.empty() ? nv.TypeAndValue.VariableName : nv.FieldName.get();
        if (field.empty()) return nv.CallerName;
        if (nv.FieldName.empty() || nv.CallerName.empty()) return field;
        return nv.CallerName + "." + field;
    }

std::string LLVMBackend::BorrowedSourceName(const NamedVariable& nv)
{
        if (!nv.BorrowedOrigin.empty()) return nv.BorrowedOrigin;
        if (!nv.CallerName.empty()) return nv.CallerName;
        return nv.TypeAndValue.VariableName;
    }

std::string LLVMBackend::DisplayDiagnosticName(std::string_view raw) const
{
        if (raw.find('$') == std::string_view::npos) return std::string(raw);
        for (const auto& [_, symbols] : functionTable)
            for (const auto& symbol : symbols)
                if (symbol.IsMethod && symbol.SourceName == raw)
                    return DisplayDiagnosticName(raw, &symbol);
        return SpellType(*this, TypeAndValue{ .TypeName = std::string(raw) });
}

std::string LLVMBackend::DisplayDiagnosticName(std::string_view raw,
                                                const FunctionSymbol* symbol) const
{
        if (symbol != nullptr && symbol->IsMethod && !symbol->IsCxx
            && !symbol->Parameters.empty() && !symbol->SourceName.empty())
        {
            TypeAndValue self = symbol->Parameters.front();
            self.Pointer = false;
            self.IsAlias = false;
            const std::string ownerPrefix = self.TypeName + ".";
            std::string_view member = symbol->SourceName;
            if (symbol->SourceName.starts_with(ownerPrefix))
                member.remove_prefix(ownerPrefix.size());
            if (!member.empty())
                return SpellType(*this, self) + "." + DisplayDiagnosticName(member);
        }
        if (raw.find('$') == std::string_view::npos) return std::string(raw);
        return SpellType(*this, TypeAndValue{ .TypeName = std::string(raw) });
}

std::string LLVMBackend::BorrowedSourceDiagnosticName(const NamedVariable& nv) const
{
        return DisplayDiagnosticName(BorrowedSourceName(nv));
}

std::string LLVMBackend::BorrowedSourceDisplayName(const NamedVariable& nv) const
{
        // A method call resolved to a symbol with a self parameter names its owner type.
        if (auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(nv.Primary))
            if (const llvm::Function* callee = call->getCalledFunction())
                if (const FunctionSymbol* sym = FindSymbolForFunction(callee);
                    sym != nullptr && sym->IsMethod && !sym->IsCxx && !sym->Parameters.empty()
                    && !sym->SourceName.empty())
                {
                    return DisplayDiagnosticName(sym->SourceName, sym);
                }
        std::string raw = BorrowedSourceName(nv);
        return DisplayDiagnosticName(raw);
    }

void LLVMBackend::RecordTempUniqueFieldArgs(llvm::Value* callResult, const std::string& functionName,
                                            const std::vector<NamedVariable>& args,
                                            llvm::CallBase* producingCall)
{
        // An in-place ctor's result is its slot or a load of it: ledger THAT, read the call's args.
        auto* call = producingCall != nullptr ? producingCall : ProducingCallOf(callResult);
        if (call == nullptr || callResult == nullptr) return;
        const llvm::Function* callee = call->getCalledFunction();
        if (callee == nullptr) return;
        for (unsigned i = 0; i < call->arg_size(); ++i)
        {
            llvm::Value* argVal = call->getArgOperand(i);
            bool carries = JoinCarriesOwningTempUniqueField(argVal);
            // A chain hop: the argument is itself a call whose callee is still below, so it is
            // only the temp's field if that hop proves. Carry its conditions forward.
            const PendingLaunderTempUniqueField* pendingArg =
                carries ? nullptr : FindPendingLaunderTempUniqueField(argVal);
            if (!carries && pendingArg == nullptr) continue;
            std::string access;
            // A blessed unique<X> argument arrived through get()/release(), so match its SOURCE.
            const llvm::Value* matchVal = argVal;
            if (auto srcIt = coreUniqueGetterSource_.find(argVal);
                srcIt != coreUniqueGetterSource_.end())
                matchVal = srcIt->second;
            for (const auto& nv : args)
                if (nv.Primary == argVal || nv.Primary == matchVal)
                { access = DescribeUniqueFieldAccess(nv); break; }
            TempUniqueFieldArg entry{ callee, i, functionName, access, sourceFileName,
                                      currentLine, currentColumn,
                                      carries && !IsLedgeredOwningTempUniqueField(argVal) };
            if (pendingArg != nullptr) entry.LaunderConds = pendingArg->Conds;
            const LaunderedTempUniqueField* inner = FindLaunderedTempUniqueField(argVal);
            std::string innerAccess = inner != nullptr ? inner->Access
                : (pendingArg != nullptr ? pendingArg->Access : access);
            bool bodyReadable = FunctionBodyIsComplete(callee);
            // The callee may hand the parameter straight back out. Re-ledger the RESULT so the
            // existing escape guards see the laundered value as the temp field it still is.
            if (carries && bodyReadable && ParameterMayReachReturn(callee, i))
            {
                RegisterOwningTempUniqueField(callResult);
                RegisterLaunderedTempUniqueField(callResult, functionName, innerAccess);
            }
            else
            {
                // No readable body here, or the hop feeding this one is itself unproven: record
                // the result as a CANDIDATE so the destination sites can defer their own answer.
                std::vector<std::pair<const llvm::Function*, unsigned>> conds =
                    pendingArg != nullptr ? pendingArg->Conds
                                          : std::vector<std::pair<const llvm::Function*, unsigned>>{};
                if (!bodyReadable) conds.push_back({ callee, i });
                else if (!ParameterMayReachReturn(callee, i)) conds.clear();
                RegisterPendingLaunderTempUniqueField(callResult, conds, functionName, innerAccess);
            }
            std::string destKind;
            // Answer NOW when the body already proves it AND the argument is already known to be
            // the field; otherwise defer (callee defined below, or an unproven chain hop).
            if (carries && entry.LaunderConds.empty() && bodyReadable
                && ParameterProvablyRetainsArgument(callee, i, destKind))
                RejectTempUniqueFieldArgEscape(entry, destKind);
            // The field passed straight in: its owner is destroyed only once the store walk
            // proves the parameter keeps nothing (Unknown keeps it alive).
            if (carries && entry.LaunderConds.empty())
                if (llvm::StoreInst* gate = GateOwnedStructTemps({}, matchVal))
                    tempUniqueFieldGates_.push_back({ callee, i, gate });
            tempUniqueFieldArgs_.push_back(entry);
        }
    }

bool LLVMBackend::EveryImplementorRetainsInterfaceArg(const std::string& ifaceName,
        const std::string& methodName, size_t arity, unsigned paramIndex,
        std::string& destKind, std::string& implDetail)
{
        std::vector<std::string> impls;
        if (!EnumerateInterfaceImplementors(ifaceName, impls)) return false;
        const InterfaceMethod* method = FindInterfaceMethod(ifaceName, methodName, arity);
        if (method == nullptr || paramIndex >= method->Parameters.size()) return false;
        std::string firstKind, firstImpl;
        for (const std::string& impl : impls)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(impl, *method);
            // No body to read, or the implementor is emitted later: no proof, so accept.
            if (fn == nullptr || !FunctionBodyIsComplete(fn)) return false;
            std::string kind;
            // +1: the implementor's arg 0 is the receiver the interface parameter list omits.
            if (!ParameterProvablyRetainsArgument(fn, paramIndex + 1, kind)) return false;
            if (firstKind.empty()) { firstKind = kind; firstImpl = impl; }
        }
        if (firstKind.empty()) return false;
        destKind = firstKind;
        // A generic implementor is registered under its MANGLED name; the diagnostic must spell
        // it back as source, like every other user-facing surface.
        std::string implSpelling = SpellType(*this, TypeAndValue{ .TypeName = firstImpl });
        implDetail = impls.size() == 1
            ? std::format("'{}.{}' stores it into {}", implSpelling, methodName, firstKind)
            : std::format("all {} implementors store it, e.g. '{}.{}' into {}",
                          impls.size(), implSpelling, methodName, firstKind);
        return true;
}

bool LLVMBackend::InterfaceCallMayRetainBondedArg(const std::string& ifaceName,
        const std::string& methodName, size_t arity, unsigned paramIndex)
{
        std::vector<std::string> impls;
        if (!EnumerateInterfaceImplementors(ifaceName, impls)) return true;
        const InterfaceMethod* method = FindInterfaceMethod(ifaceName, methodName, arity);
        if (method == nullptr || paramIndex >= method->Parameters.size()) return true;
        for (const std::string& impl : impls)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(impl, *method);
            if (fn == nullptr || !FunctionBodyIsComplete(fn)) return true;
            if (fn->getArg(paramIndex + 1)->getType() == GetClosureFatPtrType())
            {
                bool escapes = ClosureParameterMayEscape(fn, paramIndex + 1);
                if (escapes) return true;
            }
            else if (ParameterRetainsArgument(fn, paramIndex + 1))
                return true;
        }
        return false;
}

bool LLVMBackend::EveryImplementorMayReturnInterfaceArg(const std::string& ifaceName,
        const std::string& methodName, size_t arity, unsigned paramIndex)
{
        std::vector<std::string> impls;
        if (!EnumerateInterfaceImplementors(ifaceName, impls)) return false;
        const InterfaceMethod* method = FindInterfaceMethod(ifaceName, methodName, arity);
        if (method == nullptr || paramIndex >= method->Parameters.size()) return false;
        for (const std::string& impl : impls)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(impl, *method);
            if (fn == nullptr || !FunctionBodyIsComplete(fn)) return false;
            if (!ParameterMayReachReturn(fn, paramIndex + 1)) return false;
        }
        return true;
    }

/*
 * The interface-dispatch twin of RecordTempUniqueFieldArgs. Runs at the same point in the virtual
 * call as the direct path's recorder: after the move transfer, on the emitted CallBase.
 */
void LLVMBackend::RecordTempUniqueFieldInterfaceArgs(llvm::Value* callResult,
        const std::string& ifaceName, const InterfaceMethod& method,
        const std::vector<NamedVariable>& args)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(callResult);
        if (call == nullptr) return;
        for (size_t i = 0; i < method.Parameters.size(); i++)
        {
            const TypeAndValue& param = method.Parameters[i];
            // A sink parameter states the ownership claim at the call site and is answered by the
            // sink path, exactly as in the direct call; only a PLAIN pointer reaches here.
            if (param.IsMove || !param.Pointer) continue;
            if (i + 1 >= call->arg_size()) break;
            llvm::Value* argVal = call->getArgOperand((unsigned)(i + 1));
            bool carries = JoinCarriesOwningTempUniqueField(argVal);
            // A chain hop: the argument is itself a call whose callee is still below, so it is
            // only the temp's field if that hop proves. Carry its conditions forward, exactly as
            // the direct path does.
            const PendingLaunderTempUniqueField* pendingArg =
                carries ? nullptr : FindPendingLaunderTempUniqueField(argVal);
            if (!carries && pendingArg == nullptr) continue;
            std::string access;
            // A blessed unique<X> argument arrived through get()/release(), so match its SOURCE.
            const llvm::Value* matchVal = argVal;
            if (auto srcIt = coreUniqueGetterSource_.find(argVal);
                srcIt != coreUniqueGetterSource_.end())
                matchVal = srcIt->second;
            for (const auto& nv : args)
                if (nv.Primary == argVal || nv.Primary == matchVal)
                { access = DescribeUniqueFieldAccess(nv); break; }
            if (access.empty() && pendingArg != nullptr) access = pendingArg->Access;
            TempUniqueFieldArg entry{ nullptr, (unsigned)i, ifaceName + "." + method.Name, access,
                                      sourceFileName, currentLine, currentColumn,
                                      carries && !IsLedgeredOwningTempUniqueField(argVal),
                                      ifaceName, method.Name, param.VariableName,
                                      method.Parameters.size() };
            if (pendingArg != nullptr) entry.LaunderConds = pendingArg->Conds;
            const LaunderedTempUniqueField* inner = FindLaunderedTempUniqueField(argVal);
            std::string innerAccess = inner != nullptr ? inner->Access
                : (pendingArg != nullptr ? pendingArg->Access : access);
            // Return-side laundering, ALL polarity: re-ledgering feeds a REJECTION, so it may only
            // fire when the result IS the temp's field on every implementor that can be dispatched.
            if (EveryImplementorMayReturnInterfaceArg(ifaceName, method.Name,
                                                      method.Parameters.size(), (unsigned)i))
            {
                if (entry.LaunderConds.empty())
                {
                    RegisterOwningTempUniqueField(call);
                    RegisterLaunderedTempUniqueField(call, entry.CalleeName, innerAccess);
                }
                else
                {
                    // The incoming hop is still unproven, so the result is only a CANDIDATE
                    // launder: the destination sites defer their own answer on the same conds.
                    RegisterPendingLaunderTempUniqueField(call, entry.LaunderConds,
                                                         entry.CalleeName, innerAccess);
                }
            }
            std::string destKind, implDetail;
            // Answer now when every implementor is already emitted AND the argument is already
            // known to be the field, so the diagnostic lands inside any enclosing statement scope;
            // otherwise defer to the end-of-module resolve.
            if (entry.LaunderConds.empty()
                && EveryImplementorRetainsInterfaceArg(ifaceName, method.Name,
                    method.Parameters.size(), (unsigned)i, destKind, implDetail))
                RejectTempUniqueFieldInterfaceArgEscape(entry, destKind, implDetail);
            tempUniqueFieldArgs_.push_back(entry);
        }
    }

void LLVMBackend::ResolveTempUniqueFieldArgEscapes()
{
        std::vector<TempUniqueFieldArg> pending;
        pending.swap(tempUniqueFieldArgs_);
        // ONE diagnostic per compile, not one per site: LogError throws out of this loop. The
        // loop shape is about finding the first proven entry, not about reporting them all.
        for (const auto& entry : pending)
        {
            std::string destKind;
            // A chained argument is the temp's field only if every hop below it proves.
            if (!entry.LaunderConds.empty() && !LaunderCondsAllProve(entry.LaunderConds)) continue;
            if (!entry.IfaceName.empty())
            {
                std::string implDetail;
                if (!EveryImplementorRetainsInterfaceArg(entry.IfaceName, entry.MethodName,
                        entry.Arity, entry.ArgIndex, destKind, implDetail)) continue;
                ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
                RejectTempUniqueFieldInterfaceArgEscape(entry, destKind, implDetail);
                continue;
            }
            if (!ParameterProvablyRetainsArgument(entry.Callee, entry.ArgIndex, destKind)) continue;
            // The walk is over, so sourceFileName is the MAIN file again; a call written in an
            // imported module must be reported against the file it was written in. LogError
            // THROWS, so the restore has to be RAII or it never runs.
            ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
            RejectTempUniqueFieldArgEscape(entry, destKind);
        }
    }

void LLVMBackend::ReportBorrowingHelperDepthLimit(const std::string& functionName,
        const std::string& parameterName, const std::string& argumentName)
{
        LogErrorMessage(
            "call to '{}': cannot prove that helper parameter '{}' does not store '{}' into a "
            "container that only BORROWS its elements - the helper call chain exceeds the "
            "analysis depth limit. Shorten the chain of helpers that forward '{}'.",
            { functionName, parameterName, argumentName, parameterName });
    }

bool LLVMBackend::OwningLocalBorrowingHelperRefuses(
        const OwningLocalBorrowingHelperArg& entry, const llvm::DominatorTree* dominatorTree)
{
        if (entry.RawStore != nullptr) return OwningLocalRawStoreRefuses(entry);
        if (entry.IndirectTarget != nullptr
            && (dominatorTree == nullptr
                || !FunctionPointerLocalHasSingleNamedTarget(entry.IndirectCaller,
                    entry.FunctionPointerStorage, entry.IndirectTarget, *dominatorTree)))
            return false;
        const auto summary = BorrowingContainerSinkSummaryForParameter(entry.Callee, entry.ParamIndex);
        return summary.ReachesSink() || summary.BudgetExhausted;
    }

void LLVMBackend::ReportOwningLocalBorrowingHelperRefusal(const OwningLocalBorrowingHelperArg& entry)
{
        if (entry.RawStore != nullptr) { ReportOwningLocalRawStore(entry); return; }
        const std::string functionName = SpellFunctionSymbol(*this, entry.FunctionName);
        const auto summary = BorrowingContainerSinkSummaryForParameter(entry.Callee, entry.ParamIndex);
        if (!summary.ReachesSink() && summary.BudgetExhausted)
        {
            ReportBorrowingHelperDepthLimit(functionName, entry.ParameterName, entry.ArgumentName);
            return;
        }
        if (entry.IndirectTarget != nullptr)
        {
            LogErrorMessage(
                "call through function pointer '{}': '{}' still owns the object it was given, and "
                "the target stores this argument into a container that only BORROWS its elements "
                "and never frees them, so the stored element would dangle. Transfer the object "
                "with '{}(move {})', or declare the container's element 'unique T*'.",
                { functionName, entry.ArgumentName, functionName, entry.ArgumentName });
            return;
        }
        LogErrorMessage(
            "call to '{}': '{}' still owns the object it was given, and the helper parameter "
            "'{}' stores it into a container that only BORROWS its elements and never frees "
            "them, so the stored element would dangle. Declare parameter '{}' as 'move' and "
            "call '{}(move {})', or declare the container's element 'unique T*'.",
            { functionName, entry.ArgumentName, entry.ParameterName, entry.ParameterName,
              functionName, entry.ArgumentName });
    }

void LLVMBackend::ResolveOwningLocalBorrowingHelperArgs(bool aborted)
{
        std::vector<OwningLocalBorrowingHelperArg> pending;
        pending.swap(owningLocalBorrowingHelperArgs_);
        std::unordered_map<const llvm::Function*, std::unique_ptr<llvm::DominatorTree>> dominatorTrees;
        rawPointerStores_.reset();
        for (const auto& entry : pending)
        {
            // A raw store left inside an expect_error scope: that scope was answered by another error.
            if (aborted || (entry.RawStore != nullptr && entry.Owner != 0)) continue;
            const llvm::DominatorTree* dominatorTree = nullptr;
            if (entry.IndirectTarget != nullptr)
            {
                auto& tree = dominatorTrees[entry.IndirectCaller];
                if (!tree)
                    tree = std::make_unique<llvm::DominatorTree>(
                        *const_cast<llvm::Function*>(entry.IndirectCaller));
                dominatorTree = tree.get();
            }
            if (!OwningLocalBorrowingHelperRefuses(entry, dominatorTree)) continue;
            ReportingFileScope fileScope(this, entry.File, entry.Line, entry.Column);
            ReportOwningLocalBorrowingHelperRefusal(entry);
        }
    }

bool LLVMBackend::ArgumentIsMethodReceiver(const llvm::Function* fn, unsigned argIndex) const
{
        if (fn == nullptr || argIndex != 0) return false;
        const FunctionSymbol* sym = FindSymbolForFunction(fn);
        if (sym == nullptr || !sym->IsMethod || sym->Parameters.empty()) return false;
        size_t expanded = 0;
        for (const auto& param : sym->Parameters)
            expanded += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        return fn->arg_size() == expanded || fn->arg_size() == expanded + 1;
    }

std::string LLVMBackend::DescribeCalleeParameter(const llvm::Function* fn, unsigned argIndex) const
{
        if (ArgumentIsMethodReceiver(fn, argIndex)) return "the receiver object";
        if (const FunctionSymbol* sym = FindSymbolForFunction(fn); sym != nullptr)
        {
            size_t expanded = 0;
            for (const auto& param : sym->Parameters)
                expanded += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
            unsigned llvmIndex = sym->IsMethod && fn->arg_size() == expanded + 1 ? 1u : 0u;
            for (const auto& param : sym->Parameters)
            {
                if (llvmIndex == argIndex && !param.VariableName.empty())
                    return std::format("parameter '{}'", param.VariableName);
                llvmIndex += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
            }
        }
        return std::format("parameter #{}", argIndex + 1);
    }

void LLVMBackend::RejectTempUniqueFieldArgEscape(const TempUniqueFieldArg& entry,
                                                 const std::string& destKind)
{
        if (destKind == "memory that may outlive the call on at least one arm of a join")
        {
            LogError(std::format(
                "call to '{}': borrow of a temporary's field may reach a longer-lived slot "
                "through a join (field '{}'); bind the temporary to a named local owner and "
                "pass that owner's field instead",
                entry.CalleeName, entry.Access.empty() ? "pointer" : entry.Access));
            return;
        }
        std::string what = entry.Access.empty()
            ? std::string("a unique field of a temporary")
            : std::format("unique field '{}' of a temporary", entry.Access);
        if (entry.Access.empty() && entry.ThroughJoin)
            what += ", reached through a '?:' / '" "?" "?" "' join";
        // A method RECEIVER is not a parameter the caller can re-declare, so `move` is not a
        // remedy for it and the message must not offer one.
        if (ArgumentIsMethodReceiver(entry.Callee, entry.ArgIndex))
        {
            LogError(std::format(
                "call to method '{}': the receiver is {} - '{}' stores the receiver into {}, "
                "which outlives the call, and the temporary's synthesized destructor frees the "
                "pointee at the end of this statement. Bind the whole call result to a local "
                "first and call '{}' on that local.",
                entry.CalleeName, what, entry.CalleeName, destKind, entry.CalleeName));
            return;   // LogError throws; this only says so
        }
        LogError(std::format(
            "call to '{}': cannot pass {} to plain pointer {} - '{}' stores that "
            "pointer into {}, which outlives the call, and the temporary's synthesized destructor "
            "frees the pointee at the end of this statement. Bind the whole call result to a local "
            "first and pass the field off that local, so the pointee outlives the statement - or "
            "declare the parameter 'move' and pass 'move <local>.<field>' to hand ownership over.",
            entry.CalleeName, what, DescribeCalleeParameter(entry.Callee, entry.ArgIndex),
            entry.CalleeName, destKind));
    }

/*
 * The interface-dispatch wording. It must be TRUE of a VIRTUAL site, so it says "every
 * implementor" (the ALL polarity the proof used) and names one, rather than claiming a single
 * callee the call site does not have.
 */
void LLVMBackend::RejectTempUniqueFieldInterfaceArgEscape(const TempUniqueFieldArg& entry,
        const std::string& destKind, const std::string& implDetail)
{
        std::string what = entry.Access.empty()
            ? std::string("a unique field of a temporary")
            : std::format("unique field '{}' of a temporary", entry.Access);
        if (entry.Access.empty() && entry.ThroughJoin)
            what += ", reached through a '?:' / '" "?" "?" "' join";
        std::string param = entry.ParamName.empty()
            ? std::format("parameter #{}", entry.ArgIndex + 1)
            : std::format("parameter '{}'", entry.ParamName);
        // A generic interface INSTANCE is keyed by its mangled name - spell it back as source.
        std::string spelledMethod = entry.IfaceName.empty()
            ? entry.CalleeName
            : SpellType(*this, TypeAndValue{ .TypeName = entry.IfaceName }) + "." + entry.MethodName;
        LogError(std::format(
            "call to interface method '{}': cannot pass {} to plain pointer {} - every "
            "implementor of this method stores that pointer into memory that outlives the call "
            "({}), and the temporary's synthesized destructor frees the pointee at the end of this "
            "statement. Bind the whole call result to a local first and pass the field off that "
            "local, so the pointee outlives the statement - or declare the interface parameter "
            "'move' and pass 'move <local>.<field>' to hand ownership over.",
            spelledMethod, what, param, implDetail));
    }

bool LLVMBackend::StoredValueMayBeCallerOwned(const llvm::Value* val, int depth) const
{
        if (val == nullptr || depth > kMaxRetainDepth) return true;
        // A read-only global (a string literal's address) is never freed, so it cannot be owned.
        if (const auto* g = llvm::dyn_cast<llvm::GlobalVariable>(val)) return !g->isConstant();
        if (llvm::isa<llvm::Constant>(val)) return llvm::isa<llvm::GlobalValue>(val);
        if (const auto* arg = llvm::dyn_cast<llvm::Argument>(val))
            return !ParameterIsMove(arg->getParent(), arg->getArgNo());
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(val))
            return !CalleeReturnsOwned(call->getCalledFunction());
        if (const auto* ld = llvm::dyn_cast<llvm::LoadInst>(val))
        {
            const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(ld->getPointerOperand());
            if (slot == nullptr || !AllocaIsLoadStoreOnly(slot)) return true;
            for (const llvm::User* u : slot->users())
                if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(u))
                    if (st->getPointerOperand() == slot
                        && StoredValueMayBeCallerOwned(st->getValueOperand(), depth + 1)) return true;
            return false;
        }
        if (llvm::isa<llvm::PHINode>(val) || llvm::isa<llvm::SelectInst>(val)
            || llvm::isa<llvm::ExtractValueInst>(val) || llvm::isa<llvm::InsertValueInst>(val)
            || llvm::isa<llvm::BitCastInst>(val))
        {
            for (const llvm::Use& op : llvm::cast<llvm::Instruction>(val)->operands())
                if (StoredValueMayBeCallerOwned(op.get(), depth + 1)) return true;
            return false;
        }
        return true;
    }

void LLVMBackend::RecordFunctionSymbolPlace(const std::string& key, size_t index) const
{
        const auto& symbols = functionTable.find(key)->second;
        const llvm::Function* fn = symbols[index].Function;
        if (fn == nullptr) return;
        auto [at, isNew] = functionSymbolPlaces_.try_emplace(fn, FunctionSymbolPlace{ key, index });
        if (isNew) return;
        FunctionSymbolPlace& place = at->second;
        if (place.Key == key && place.Index == index) return;
        const auto old = functionTable.find(place.Key);
        const bool oldHolds = old != functionTable.end()
            && std::any_of(old->second.begin(), old->second.end(),
                   [&](const FunctionSymbol& symbol) { return symbol.Function == fn && &symbol != &symbols[index]; });
        if (oldHolds) place.Several = true;
        else place = { key, index };
    }

// The "operator.." tail of a function table key, or empty.
static std::string OperatorNameOfKey(const std::string& key)
{
    const size_t at = key.rfind("operator");
    return at == std::string::npos || (at != 0 && key[at - 1] != '.') ? std::string() : key.substr(at);
}

bool LLVMBackend::HasGenericOperatorTemplates() const
{
    // Asked per assignment: rescan only when a template name was added.
    auto& [size, found] = genericOperatorTemplates_;
    if (size != gts.genericFunctionTemplates.size())
    {
        size = gts.genericFunctionTemplates.size();
        found = std::any_of(gts.genericFunctionTemplates.begin(), gts.genericFunctionTemplates.end(),
            [](const auto& entry) { return !OperatorNameOfKey(entry.first).empty(); });
    }
    return found;
}

bool LLVMBackend::MayBeUserOperatorToken(const std::string& token) const
{
    static const std::unordered_set<std::string> operators = {
        "+", "-", "*", "/", "%", "&", "|", "^", "~", "!", "<", ">", "<=", ">=", "==", "!=", "<=>", "<<", ">>",
        "&&", "||", "[", "->", ".", "++", "--", "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=" };
    if (operators.count(token) == 0) return false;
    if (!cxxRecordEntries_.empty()) return true;
    auto known = [&](const std::string& spelling) {
        const std::string name = "operator" + spelling;
        return userOperatorNames_.count(name) != 0 || gts.genericFunctionTemplates.count(name) != 0;
    };
    if (token == "[") return known("[]");
    if (token == ".") return known("->");
    if (token == "!=" && known("==")) return true;
    if ((token == "<" || token == ">" || token == "<=" || token == ">=") && known("<=>")) return true;
    if (token == ">" && known(">>")) return true;
    if (token.size() > 1 && token.back() == '=' && known(token.substr(0, token.size() - 1))) return true;
    return known(token);
}

void LLVMBackend::NoteUserOperator(const std::string& name, const FunctionSymbol& symbol)
{
    if (symbol.IsCoreLibraryFunction) return;
    userOperatorNames_.insert(name);
    userOperatorTakesByValue_ = userOperatorTakesByValue_ || (!symbol.IsCxx
        && std::any_of(symbol.Parameters.begin(), symbol.Parameters.end(),
            [](const auto& p) { return !p.Pointer && !IsPrimitiveTypeName(p.TypeName); }));
}

void LLVMBackend::RecordFunctionSymbols(const std::string& key)
{
        if (const std::string name = OperatorNameOfKey(key); !name.empty())
            if (const auto entry = functionTable.find(key); entry != functionTable.end())
                for (const auto& symbol : entry->second) NoteUserOperator(name, symbol);
        if (!functionSymbolPlacesBuilt_) return;
        const auto entry = functionTable.find(key);
        if (entry == functionTable.end()) return;
        for (size_t i = 0; i < entry->second.size(); ++i) RecordFunctionSymbolPlace(key, i);
    }

void LLVMBackend::RecordLastFunctionSymbol(const std::string& key)
{
        if (const std::string name = OperatorNameOfKey(key); !name.empty())
            if (const auto entry = functionTable.find(key); entry != functionTable.end() && !entry->second.empty())
                NoteUserOperator(name, entry->second.back());
        if (!functionSymbolPlacesBuilt_) return;
        const auto entry = functionTable.find(key);
        if (entry != functionTable.end() && !entry->second.empty())
            RecordFunctionSymbolPlace(key, entry->second.size() - 1);
    }

LLVMBackend::FunctionSymbol* LLVMBackend::FindMutableSymbolForFunction(llvm::Function* fn)
{
        return const_cast<FunctionSymbol*>(FindSymbolForFunction(fn));
    }

const LLVMBackend::FunctionSymbol* LLVMBackend::FindSymbolForFunction(
    const llvm::Function* fn, std::string* keyOut) const
{
        if (keyOut != nullptr) keyOut->clear();
        if (fn == nullptr) return nullptr;
        if (!functionSymbolPlacesBuilt_)
        {
            functionSymbolPlaces_.clear();
            for (const auto& [key, symbols] : functionTable)
                for (size_t i = 0; i < symbols.size(); ++i) RecordFunctionSymbolPlace(key, i);
            functionSymbolPlacesBuilt_ = true;
        }

        // The first symbol of `fn` in table order, and whether there is another.
        struct Found { const FunctionSymbol* Symbol = nullptr; FunctionSymbolPlace Place; };
        auto scan = [&]() {
            Found found;
            for (const auto& [key, symbols] : functionTable)
                for (size_t i = 0; i < symbols.size(); ++i)
                {
                    if (symbols[i].Function != fn) continue;
                    if (found.Symbol != nullptr) { found.Place.Several = true; return found; }
                    found = { &symbols[i], { key, i } };
                }
            return found;
        };

        const FunctionSymbol* result = nullptr;
        auto at = functionSymbolPlaces_.find(fn);
        if (at != functionSymbolPlaces_.end())
        {
            FunctionSymbolPlace& place = at->second;
            if (!place.Several)
                if (const auto entry = functionTable.find(place.Key); entry != functionTable.end())
                {
                    const auto& symbols = entry->second;
                    for (size_t i = 0; i <= symbols.size() && result == nullptr; ++i)
                    {
                        // The recorded index first, then the rest of the overload set.
                        const size_t index = i == 0 ? place.Index : i - 1;
                        if (index < symbols.size() && symbols[index].Function == fn)
                        {
                            result = &symbols[index];
                            place.Index = index;
                        }
                    }
                }
            if (result == nullptr)
            {
                // An erased symbol keeps its stale place: code that filters an overload set puts it back.
                Found found = scan();
                result = found.Symbol;
                if (result != nullptr) place = std::move(found.Place);
            }
            if (keyOut != nullptr && result != nullptr) *keyOut = place.Key;
        }
#if defined(NDEBUG)
        static const bool verify = std::getenv("CFLAT_VERIFY_FNINDEX") != nullptr;
#else
        constexpr bool verify = true;
#endif
        if (verify && scan().Symbol != result)
            llvm::report_fatal_error(llvm::Twine("function symbol index mismatch for ") + fn->getName());
        return result;
    }

bool LLVMBackend::IsRegisteredClosureCopyFunction(const llvm::Function* fn) const
{
        if (fn == nullptr) return false;
        auto copyIt = functionTable.find("copy");
        if (copyIt == functionTable.end()) return false;
        for (const auto& symbol : copyIt->second)
            if (symbol.Function == fn && symbol.ReturnType.TypeName == "__closure_fat_ptr"
                && symbol.ReturnType.IsMove && symbol.Parameters.size() == 1
                && symbol.Parameters[0].TypeName == "__closure_fat_ptr")
                return true;
        return false;
    }

bool LLVMBackend::CalleeReturnsOwned(const llvm::Function* fn) const
{
        const FunctionSymbol* sym = FindSymbolForFunction(fn);
        return sym != nullptr && sym->ReturnsOwned;
    }

bool LLVMBackend::ReturnBorrowedArguments(const llvm::Function* fn,
                                          std::vector<std::pair<unsigned, unsigned>>& out, bool* pending)
{
        out.clear();
        if (pending != nullptr) *pending = false;
        if (fn == nullptr) return false;
        if (auto it = returnBorrowMemo_.find(fn); it != returnBorrowMemo_.end())
        {
            out = it->second.second;
            return it->second.first;
        }
        const FunctionSymbol* sym = FindSymbolForFunction(fn);
        if (sym == nullptr || sym->IsCxx || sym->Recipe.hasLowering) return false;
        // Parse-tree facts: definition-order independent and round-tripped by the --init cache.
        auto parseTreeAnswer = [&]() {
            out.clear();
            if (sym->ReturnsGlobalBorrow) return true;
            if (sym->ReturnsSingleParameterIndex >= 0
                && static_cast<size_t>(sym->ReturnsSingleParameterIndex) < fn->arg_size()
                && sym->Parameters.size() == fn->arg_size())
            {
                out.push_back({ static_cast<unsigned>(sym->ReturnsSingleParameterIndex), 0u });
                return true;
            }
            return false;
        };
        // Core bodies are only present on a cold cache: decide them from the cached facts alone.
        const bool fatReturn = GetFatPtrType() != nullptr && fn->getReturnType() == GetFatPtrType();
        bool complete = !fn->isDeclaration() && fn != currentFunction && !sym->IsCoreLibraryFunction
            && (fn->getReturnType()->isPointerTy() || fatReturn);
        if (complete)
            for (const auto& block : *fn)
                if (cflat_llvm::GetTerminatorOrNull(&block) == nullptr)
                {
                    complete = false;
                    break;
                }
        if (complete && returnBorrowInProgress_.count(fn) != 0)
        {
            // Recursion: the current approximation (bottom = borrows nothing); the outermost
            // summary iterates to a fixed point.
            returnBorrowProvisional_ = true;
            auto it = returnBorrowApprox_.find(fn);
            if (it == returnBorrowApprox_.end()) return true;
            out = it->second.second;
            return it->second.first;
        }
        if (!complete || !returnBorrowInProgress_.insert(fn).second)
        {
            if (parseTreeAnswer()) return true;
            // A CFlat body still to be emitted (defined later, or the one being emitted).
            const bool later = !complete && !sym->IsCoreLibraryFunction
                && (fn->getReturnType()->isPointerTy() || fatReturn);
            if (later && pending != nullptr) *pending = true;
            return false;
        }
        bool anyPending = false;
        const bool enclosingProvisional = returnBorrowProvisional_;
        returnBorrowProvisional_ = false;

        std::set<std::pair<unsigned, unsigned>> borrowed;
        bool known = true;
        std::set<std::pair<const llvm::Value*, unsigned>> seen;
        std::function<void(const llvm::Value*, int)> visitFat;
        std::function<void(const llvm::Value*, int, unsigned)> visit =
            [&](const llvm::Value* value, int depth, unsigned derefs) {
            if (!known) return;
            if (value == nullptr || depth > 16 || derefs > 4)
            {
                known = false;
                return;
            }
            value = value->stripPointerCasts();
            while (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                value = gep->getPointerOperand()->stripPointerCasts();
            if (!seen.insert({ value, derefs }).second) return;
            if (llvm::isa<llvm::Constant>(value)) return;  // null, a global, a function
            if (const auto* argument = llvm::dyn_cast<llvm::Argument>(value))
            {
                borrowed.insert({ argument->getArgNo(), derefs });
                return;
            }
            if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            {
                for (const llvm::Value* incoming : phi->incoming_values()) visit(incoming, depth + 1, derefs);
                return;
            }
            if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            {
                visit(select->getTrueValue(), depth + 1, derefs);
                visit(select->getFalseValue(), depth + 1, derefs);
                return;
            }
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            {
                const llvm::Function* callee = call->getCalledFunction();
                if (callee != nullptr && callee->isIntrinsic())
                {
                    known = false;
                    return;
                }
                if (callee != nullptr && CalleeReturnsOwned(callee)) return;
                if (callee == nullptr && call->getMetadata("cflat.borrowed-pointer-return") == nullptr)
                    return;
                std::vector<std::pair<unsigned, unsigned>> forwarded;
                bool calleePending = false;
                const bool narrowedCall = callee != nullptr && ReturnBorrowedArguments(callee, forwarded, &calleePending);
                if (calleePending) anyPending = true;
                if (narrowedCall)
                {
                    for (auto [index, levels] : forwarded)
                    {
                        if (index >= call->arg_size())
                        {
                            known = false;
                            return;
                        }
                        const llvm::Value* passed = call->getArgOperand(index);
                        // An interface argument forwarded whole: its data half is what is borrowed.
                        if (!passed->getType()->isPointerTy())
                        {
                            if (derefs + levels != 0) known = false;
                            else visitFat(passed, depth + 1);
                            if (!known) return;
                            continue;
                        }
                        visit(passed, depth + 1, derefs + levels);
                    }
                    return;
                }
                for (const llvm::Value* argument : call->args())
                    if (argument->getType()->isPointerTy()) visit(argument, depth + 1, 0);
                return;
            }
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                const llvm::Value* address = load->getPointerOperand()->stripPointerCasts();
                const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address);
                if (slot == nullptr || !slot->getAllocatedType()->isPointerTy())
                {
                    // A pointer read out of memory reached through a value: one more dereference.
                    // Only within the pointed-to object: a read past it (`h[1].p`) is unknown.
                    for (const llvm::Value* step = load->getPointerOperand()->stripPointerCasts();
                         const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(step);
                         step = gep->getPointerOperand()->stripPointerCasts())
                    {
                        const auto* first = gep->getNumIndices() == 0
                            ? nullptr : llvm::dyn_cast<llvm::ConstantInt>(gep->idx_begin()->get());
                        if (first == nullptr || !first->isZero())
                        {
                            known = false;
                            return;
                        }
                    }
                    visit(address, depth + 1, derefs + 1);
                    return;
                }
                bool anyStore = false;
                for (const llvm::User* user : slot->users())
                {
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    {
                        if (store->getPointerOperand()->stripPointerCasts() != slot)
                        {
                            known = false;
                            return;
                        }
                        anyStore = true;
                        visit(store->getValueOperand(), depth + 1, derefs);
                        continue;
                    }
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                        intrinsic != nullptr
                        && (intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_declare
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_value
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_start
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_end))
                        continue;
                    known = false;
                    return;
                }
                if (!anyStore) known = false;
                return;
            }
            known = false;  // a frame address, an integer cast, an aggregate extract
        };
        /*
         * The data half of an interface value: a constant `{vtable, @g}`, an insertvalue chain, a
         * phi/select of those, a forwarding call, or a reload of a never-escaped local fat slot.
         */
        visitFat = [&](const llvm::Value* value, int depth) {
            if (!known) return;
            if (value == nullptr || depth > 16)
            {
                known = false;
                return;
            }
            if (llvm::isa<llvm::UndefValue>(value) || llvm::isa<llvm::ConstantAggregateZero>(value)) return;
            // An interface parameter returned as is: a borrow of that argument's object.
            if (const auto* argument = llvm::dyn_cast<llvm::Argument>(value))
            {
                borrowed.insert({ argument->getArgNo(), 0u });
                return;
            }
            if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value))
            {
                if (const llvm::Constant* data = constant->getAggregateElement(1u))
                    visit(data, depth + 1, 0);
                return;
            }
            if (const auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value))
            {
                if (insert->getNumIndices() != 1)
                {
                    known = false;
                    return;
                }
                if (insert->getIndices()[0] == 1) visit(insert->getInsertedValueOperand(), depth + 1, 0);
                else visitFat(insert->getAggregateOperand(), depth + 1);
                return;
            }
            if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            {
                for (const llvm::Value* incoming : phi->incoming_values()) visitFat(incoming, depth + 1);
                return;
            }
            if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            {
                visitFat(select->getTrueValue(), depth + 1);
                visitFat(select->getFalseValue(), depth + 1);
                return;
            }
            if (llvm::isa<llvm::CallBase>(value))
            {
                visit(value, depth + 1, 0);
                return;
            }
            if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                const llvm::Value* address = load->getPointerOperand()->stripPointerCasts();
                const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address);
                if (slot == nullptr && !llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(address)))
                {
                    // An interface read out of memory reached through a value: its data word is one
                    // dereference from that value, within the pointed-to object only.
                    for (const llvm::Value* step = address; const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(step);
                         step = gep->getPointerOperand()->stripPointerCasts())
                    {
                        const auto* first = gep->getNumIndices() == 0
                            ? nullptr : llvm::dyn_cast<llvm::ConstantInt>(gep->idx_begin()->get());
                        if (first == nullptr || !first->isZero())
                        {
                            known = false;
                            return;
                        }
                    }
                    visit(address, depth + 1, 1);
                    return;
                }
                if (slot == nullptr || slot->getAllocatedType() != value->getType())
                {
                    known = false;
                    return;
                }
                bool anyStore = false;
                for (const llvm::User* user : slot->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == slot
                        && store->getValueOperand() != slot)
                    {
                        anyStore = true;
                        visitFat(store->getValueOperand(), depth + 1);
                        continue;
                    }
                    // A half read in place (`node.kind()` loads the vtable / data words).
                    if (const auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
                        gep != nullptr && gep->getPointerOperand() == slot
                        && std::all_of(gep->user_begin(), gep->user_end(),
                                       [](const llvm::User* reader) { return llvm::isa<llvm::LoadInst>(reader); }))
                        continue;
                    if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                        intrinsic != nullptr
                        && (intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_declare
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::dbg_value
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_start
                            || intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_end))
                        continue;
                    known = false;
                    return;
                }
                if (!anyStore) known = false;
                return;
            }
            known = false;
        };
        for (const auto& block : *fn)
            if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(cflat_llvm::GetTerminatorOrNull(&block)))
            {
                const llvm::Value* returned = ret->getReturnValue();
                // An interface result: what its data half borrows.
                if (fatReturn)
                {
                    visitFat(returned, 0);
                    continue;
                }
                visit(returned, 0, 0);
            }
        returnBorrowInProgress_.erase(fn);
        const bool provisional = returnBorrowProvisional_;
        returnBorrowProvisional_ = enclosingProvisional || provisional;
        if (anyPending)
        {
            if (returnBorrowInProgress_.empty())
            {
                returnBorrowApprox_.clear();
                returnBorrowIterations_ = 0;
                returnBorrowApproxChanged_ = false;
            }
            if (parseTreeAnswer()) return true;
            out.clear();
            if (pending != nullptr) *pending = true;
            return false;
        }
        // A read through an argument (`return h->p;`) names what the caller's memory held at the
        // call only when the body writes no memory outside its own frame: a store through a
        // parameter (`a->p = q; return a->p;`) or a call that may do so makes the answer unknown.
        if (known && std::any_of(borrowed.begin(), borrowed.end(), [](const auto& entry) { return entry.second > 0; }))
        {
            auto frameOnly = [](const llvm::Value* address) {
                return llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(address));
            };
            // The hidden element-count out-parameter of a `T[]` return holds only the count.
            const llvm::Argument* countArgument = ReturnCarriesRawArrayCount(sym->ReturnType) && !fn->arg_empty()
                ? &*std::prev(fn->arg_end()) : nullptr;
            for (const auto& block : *fn)
            {
                for (const auto& instruction : block)
                {
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction))
                    {
                        const bool countStore = countArgument != nullptr
                            && store->getPointerOperand() == countArgument
                            && store->getValueOperand()->getType()->isIntegerTy();
                        if (!countStore && !frameOnly(store->getPointerOperand())) known = false;
                    }
                    else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                    {
                        if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call))
                        {
                            const auto id = intrinsic->getIntrinsicID();
                            if ((id == llvm::Intrinsic::memcpy || id == llvm::Intrinsic::memmove
                                 || id == llvm::Intrinsic::memset)
                                && !frameOnly(intrinsic->getArgOperand(0)))
                                known = false;
                            continue;
                        }
                        for (const llvm::Value* argument : call->args())
                            if (!llvm::isa<llvm::Constant>(argument)
                                && ((argument->getType()->isPointerTy() && !frameOnly(argument))
                                    || argument->getType()->isAggregateType()))  // an interface's data word
                                known = false;
                    }
                    if (!known) break;
                }
                if (!known) break;
            }
        }
        if (known) out.assign(borrowed.begin(), borrowed.end());
        else if (!parseTreeAnswer()) out.clear();
        else known = true;
        if (provisional)
        {
            std::pair<bool, std::vector<std::pair<unsigned, unsigned>>> now{ known, out };
            auto it = returnBorrowApprox_.find(fn);
            if (it == returnBorrowApprox_.end() || it->second != now)
            {
                returnBorrowApprox_[fn] = now;
                returnBorrowApproxChanged_ = true;
            }
            if (!returnBorrowInProgress_.empty()) return known;  // an enclosing summary iterates
            // Outermost of a recursive group: re-run until no approximation moves (monotone, so a
            // small cap only guards pathological input; hitting it answers unknown).
            returnBorrowProvisional_ = enclosingProvisional;
            if (returnBorrowApproxChanged_ && returnBorrowIterations_ < 12)
            {
                returnBorrowApproxChanged_ = false;
                ++returnBorrowIterations_;
                return ReturnBorrowedArguments(fn, out, pending);
            }
            if (returnBorrowApproxChanged_)
            {
                known = false;
                out.clear();
            }
            returnBorrowApprox_.clear();
            returnBorrowIterations_ = 0;
            returnBorrowApproxChanged_ = false;
        }
        returnBorrowMemo_[fn] = { known, out };
        return known;
    }

bool LLVMBackend::ParameterIsMove(const llvm::Function* fn, unsigned argIndex) const
{
        const FunctionSymbol* sym = FindSymbolForFunction(fn);
        if (sym == nullptr || sym->Recipe.hasLowering) return false;
        if (ArgumentIsMethodReceiver(fn, argIndex)) return false;
        size_t expanded = 0;
        for (const auto& param : sym->Parameters)
            expanded += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        unsigned llvmIndex = sym->IsMethod && fn->arg_size() == expanded + 1 ? 1u : 0u;
        for (const auto& param : sym->Parameters)
        {
            if (llvmIndex == argIndex) return param.IsMove;
            if (ParameterCarriesRawArrayCount(param) && llvmIndex + 1 == argIndex)
                return false;
            llvmIndex += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        }
        return false;
    }

llvm::Type* LLVMBackend::ParameterPointeeStructType(const llvm::Function* fn, unsigned argIndex) const
{
        const FunctionSymbol* sym = FindSymbolForFunction(fn);
        if (sym == nullptr || sym->Recipe.hasLowering || sym->IsCxx || ArgumentIsMethodReceiver(fn, argIndex))
            return nullptr;
        size_t expanded = 0;
        for (const auto& param : sym->Parameters)
            expanded += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        unsigned llvmIndex = sym->IsMethod && fn->arg_size() == expanded + 1 ? 1u : 0u;
        for (const auto& param : sym->Parameters)
        {
            if (llvmIndex == argIndex)
            {
                // A single-level pointer to a named struct: the callee reads one such object.
                if (!param.Pointer || param.PointerDepth > 1 || ParameterCarriesRawArrayCount(param)
                    || param.TypeName.empty())
                    return nullptr;
                return llvm::StructType::getTypeByName(*context, param.TypeName);
            }
            llvmIndex += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
        }
        return nullptr;
    }

bool LLVMBackend::TypeHoldsPointer(const llvm::Type* t) const
{
        if (t == nullptr || t->isPointerTy()) return true;
        // A cflat union lowers to a byte blob, so the field walk below cannot see the pointer
        // arm: answer from the declaration instead.
        if (const auto* st = llvm::dyn_cast<llvm::StructType>(t); st != nullptr && st->hasName())
        {
            auto it = dataStructures.find(st->getName().str());
            if (it != dataStructures.end() && it->second.IsUnion) return true;
        }
        for (unsigned i = 0; i < t->getNumContainedTypes(); ++i)
            if (TypeHoldsPointer(t->getContainedType(i))) return true;
        return false;
    }

bool LLVMBackend::CallIsPointerOpaqueIntrinsic(const llvm::Function* callee) const
{
        llvm::StringRef n = callee->getName();
        return n.starts_with("llvm.dbg.") || n.starts_with("llvm.lifetime.")
            || n.starts_with("llvm.mem");
    }

bool LLVMBackend::AllocaIsLoadStoreOnly(const llvm::AllocaInst* slot) const
{
        for (const llvm::User* u : slot->users())
        {
            if (llvm::isa<llvm::LoadInst>(u)) continue;
            if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(u))
                if (st->getPointerOperand() == slot) continue;
            // Only debug/lifetime markers are inert here: llvm.mem* would copy the parked
            // POINTER VALUE out of the slot, which is an escape.
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(u))
                if (const llvm::Function* f = call->getCalledFunction(); f != nullptr
                    && (f->getName().starts_with("llvm.dbg.")
                        || f->getName().starts_with("llvm.lifetime."))) continue;
            return false;
        }
        return true;
    }

void LLVMBackend::RegisterOwnedNewTemp(llvm::Value* value, const std::string& typeName, uint64_t allocAlign)
{
        if (value == nullptr || !value->getType()->isPointerTy()) return;
        for (auto& e : ownedNewTemps_)
            if (e.Value == value) return;
        ownedNewTemps_.push_back({ value, typeName, allocAlign });
    }

const LLVMBackend::OwnedNewTemp* LLVMBackend::FindOwnedNewTemp(llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& e : ownedNewTemps_)
            if (e.Value == value) return &e;
        return nullptr;
    }

bool LLVMBackend::IsOwnedNewTemp(llvm::Value* value) const
{
        return FindOwnedNewTemp(value) != nullptr;
    }

void LLVMBackend::RegisterRawArrayResult(llvm::Value* value, llvm::Value* count,
                                         uint64_t allocAlign, bool owns,
                                         llvm::Value* runtimeOwns, bool isArrayView,
                                         bool countKnown,
                                         std::vector<size_t> countSourceParams)
{
        if (value == nullptr || !value->getType()->isPointerTy()
            || (count == nullptr && !owns && runtimeOwns == nullptr)) return;
        for (auto& entry : rawArrayResults_)
            if (entry.Value == value)
            {
                if (count != nullptr)
                {
                    entry.Count = count;
                    entry.PointeeCount = nullptr;  // a re-registered own count drops a stale pair
                }
                entry.AllocAlign = allocAlign;
                entry.Owns = entry.Owns || owns;
                if (runtimeOwns != nullptr) entry.RuntimeOwns = runtimeOwns;
                entry.IsArrayView = entry.IsArrayView || isArrayView;
                entry.CountKnown = entry.CountKnown && countKnown;
                for (size_t index : countSourceParams)
                    if (std::find(entry.CountSourceParams.begin(), entry.CountSourceParams.end(), index)
                        == entry.CountSourceParams.end())
                        entry.CountSourceParams.push_back(index);
                return;
            }
        rawArrayResults_.push_back({ value, count, allocAlign, owns, runtimeOwns, isArrayView,
                                     countKnown, std::move(countSourceParams) });
    }

void LLVMBackend::MarkRawArrayResultFixedJoin(llvm::Value* value)
{
        for (auto& entry : rawArrayResults_)
            if (entry.Value == value) entry.FixedArrayJoin = true;
    }

const LLVMBackend::RawArrayResult* LLVMBackend::FindRawArrayResult(llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& entry : rawArrayResults_)
            if (entry.Value == value) return &entry;
        return nullptr;
    }

bool LLVMBackend::IsRawArrayResult(llvm::Value* value) const
{
        return FindRawArrayResult(value) != nullptr;
    }

bool LLVMBackend::RawArrayResultOwns(llvm::Value* value) const
{
        const auto* entry = FindRawArrayResult(value);
        return entry != nullptr && entry->Owns;
    }

bool LLVMBackend::RawArrayResultMayOwn(llvm::Value* value) const
{
        const auto* entry = FindRawArrayResult(value);
        if (entry == nullptr) return false;
        if (entry->Owns) return true;
        if (auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(entry->RuntimeOwns))
            return !constant->isZero();
        return entry->RuntimeOwns != nullptr;
    }

llvm::Value* LLVMBackend::RawArrayCountOf(llvm::Value* value) const
{
        const auto* entry = FindRawArrayResult(value);
        return entry != nullptr ? entry->Count : nullptr;
    }

void LLVMBackend::PropagateOwnedNewTemp(llvm::Value* from, llvm::Value* to)
{
        const OwnedNewTemp* src = FindOwnedNewTemp(from);
        if (src == nullptr || to == nullptr) return;
        RegisterOwnedNewTemp(to, src->TypeName, src->AllocAlign);
    }

void LLVMBackend::RegisterFatInterfaceValueTypeName(llvm::Value* value, const std::string& ifaceName)
{
        if (value == nullptr || ifaceName.empty() || !IsInterfaceFatValue(value)) return;
        for (auto& entry : fatInterfaceValueTypeNames_)
            if (entry.first == value) { entry.second = ifaceName; return; }
        fatInterfaceValueTypeNames_.push_back({ value, ifaceName });
    }

std::string LLVMBackend::FindFatInterfaceValueTypeName(const llvm::Value* value) const
{
        for (const auto& entry : fatInterfaceValueTypeNames_)
            if (entry.first == value) return entry.second;
        return {};
    }

std::string LLVMBackend::ResolveFatInterfaceSrcName(const llvm::Value* value, const std::string& declaredName) const
{
        return !declaredName.empty() ? declaredName : FindFatInterfaceValueTypeName(value);
    }

void LLVMBackend::RegisterValueElementTypeName(llvm::Value* value, const std::string& typeName)
{
        if (value == nullptr || typeName.empty() || !value->getType()->isPointerTy()) return;
        for (auto& entry : valueElementTypeNames_)
            if (entry.first == value) { entry.second = typeName; return; }
        valueElementTypeNames_.push_back({ value, typeName });
    }

std::string LLVMBackend::FindValueElementTypeName(llvm::Value* value) const
{
        if (value == nullptr) return {};
        for (const auto& entry : valueElementTypeNames_)
            if (entry.first == value) return entry.second;
        return {};
    }

void LLVMBackend::RegisterViewJoinType(llvm::Value* value, const LLVMBackend::TypeAndValue& elementType)
{
        if (value == nullptr || !value->getType()->isPointerTy() || !elementType.IsArrayView) return;
        for (auto& entry : viewJoinTypes_)
            if (entry.first == value) { entry.second = elementType; return; }
        viewJoinTypes_.push_back({ value, elementType });
    }

const LLVMBackend::TypeAndValue* LLVMBackend::FindViewJoinType(llvm::Value* value) const
{
        if (value == nullptr) return nullptr;
        for (const auto& entry : viewJoinTypes_)
            if (entry.first == value) return &entry.second;
        return nullptr;
    }

std::string LLVMBackend::FindDeclaredElementTypeNameForStorage(const llvm::Value* storage) const
{
        if (storage == nullptr) return {};
        // Only a SINGLE-LEVEL thin `T*` names the class its loaded value points AT. A `T**`
        // (ElemPointer), a `T[]` view, a simd/const-array slot or an interface slot all load to a
        // bare ptr whose TypeName is the ELEMENT class, so boxing one would attach a class vtable
        // to something that is not an instance of it - silent type confusion.
        auto pick = [](const NamedVariable& nv) -> std::string {
            const auto& tv = nv.TypeAndValue;
            if (!tv.Pointer || tv.ElemPointer || tv.IsArrayView || tv.IsSimd
                || tv.IsInterface || tv.IsInterfacePointer || tv.ConstArraySize != 0)
                return {};
            return tv.TypeName;
        };
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            for (const auto& [name, nv] : frame.namedVariable)
                if (nv.Storage == storage) return pick(nv);
            for (const auto& [name, nv] : frame.functionArgument)
                if (nv.Storage == storage) return pick(nv);
        }
        return {};
    }

const LLVMBackend::TypeAndValue* LLVMBackend::FindDeclaredTypeAndValueForStorage(const llvm::Value* storage) const
{
        if (storage == nullptr) return nullptr;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            for (const auto& [name, nv] : frame.namedVariable)
                if (nv.Storage == storage) return &nv.TypeAndValue;
            for (const auto& [name, nv] : frame.functionArgument)
                if (nv.Storage == storage) return &nv.TypeAndValue;
        }
        return FindDeclaredGlobalTypeAndValueForStorage(storage);
    }

const LLVMBackend::TypeAndValue* LLVMBackend::FindDeclaredGlobalTypeAndValueForStorage(const llvm::Value* storage) const
{
        // Every registered global is a GlobalVariable; a field or element address never matches.
        if (storage == nullptr || !llvm::isa<llvm::GlobalVariable>(storage)) return nullptr;
        for (const auto& [name, gVar] : globalNamedVariable)
        {
            if (gVar != storage) continue;
            auto typeIt = globalVariableTypes.find(name);
            return typeIt != globalVariableTypes.end() ? &typeIt->second : nullptr;
        }
        return nullptr;
    }

/*
 * The declared field at LLVM element `index` of a registered named struct, or nullptr.
 * Answers only what it can PROVE: the declared StructFields list and the LLVM element list must
 * be the same list, else the index would blame the wrong field (union, padded layout).
 */
const LLVMBackend::TypeAndValue* LLVMBackend::FindDeclaredFieldOfStructType(
        const llvm::StructType* structType, uint64_t index) const
{
        if (structType == nullptr || !structType->hasName()) return nullptr;
        auto entry = dataStructures.find(structType->getName().str());
        if (entry == dataStructures.end()) return nullptr;
        const auto& fields = entry->second.StructFields;
        if (entry->second.IsUnion
            || (!entry->second.CxxOffsetLayout && fields.size() != structType->getNumElements())) return nullptr;
        if (entry->second.CxxOffsetLayout)
            for (size_t semantic = 0; semantic < entry->second.CxxFieldElements.size(); ++semantic)
                if (entry->second.CxxFieldElements[semantic] == index) return &fields[semantic];
        if (entry->second.CxxOffsetLayout) return nullptr;
        if (index >= fields.size()) return nullptr;
        return &fields[index];
}

/*
 * A struct-FIELD read has no declared local slot: its storage is a struct GEP, so the sibling
 * FindDeclaredTypeAndValueForStorage finds nothing. Recover the field's declared type from the
 * GEP's own source struct type, the same recovery the call door does from a name.
 * Requires a constant two-index GEP over a registered named struct; anything else stays unnamed.
 */
const LLVMBackend::TypeAndValue* LLVMBackend::FindDeclaredFieldTypeAndValueForStorage(
        const llvm::Value* storage) const
{
        const auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(storage);
        if (gep == nullptr) return nullptr;
        if (const llvm::MDNode* field = gep->getMetadata("cflat.cxx.field"))
        {
            if (field->getNumOperands() != 2) return nullptr;
            auto* typeName = llvm::dyn_cast<llvm::MDString>(field->getOperand(0));
            auto* index = llvm::mdconst::dyn_extract<llvm::ConstantInt>(field->getOperand(1));
            if (typeName == nullptr || index == nullptr) return nullptr;
            auto it = dataStructures.find(typeName->getString().str());
            if (it == dataStructures.end()) return nullptr;
            const auto& fields = it->second.StructFields;
            if (!it->second.CxxOffsetLayout || index->getZExtValue() >= fields.size()) return nullptr;
            return &fields[index->getZExtValue()];
        }
        if (gep->getNumIndices() != 2) return nullptr;
        auto* first = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
        auto* second = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(2));
        if (first == nullptr || second == nullptr || !first->isZero()) return nullptr;
        return FindDeclaredFieldOfStructType(
            llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType()), second->getZExtValue());
}

/*
 * Same question for a field read off a by-VALUE struct that never reached memory - a call result
 * addressed by `extractvalue` rather than by a GEP. One index only: the aggregate operand names
 * the struct the field is declared on.
 */
const LLVMBackend::TypeAndValue* LLVMBackend::FindDeclaredFieldTypeAndValueForValue(
        const llvm::Value* value) const
{
        const auto* extract = llvm::dyn_cast_or_null<llvm::ExtractValueInst>(value);
        if (extract == nullptr || extract->getNumIndices() != 1) return nullptr;
        return FindDeclaredFieldOfStructType(
            llvm::dyn_cast<llvm::StructType>(extract->getAggregateOperand()->getType()),
            extract->getIndices()[0]);
}

std::string LLVMBackend::ResolvePointerElementTypeName(llvm::Value* value) const
{
        std::string name = FindValueElementTypeName(value);
        if (!name.empty()) return name;
        if (auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(value))
        {
            const auto* symbol = FindSymbolForFunction(call->getCalledFunction());
            if (symbol == nullptr) return {};
            const auto& tv = symbol->ReturnType;
            if (!tv.Pointer || tv.ElemPointer || tv.IsArrayView || tv.IsSimd
                || tv.IsInterface || tv.IsInterfacePointer || tv.ConstArraySize != 0)
                return {};
            return tv.TypeName;
        }
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        if (load == nullptr) return {};
        return FindDeclaredElementTypeNameForStorage(load->getPointerOperand());
}

void LLVMBackend::RegisterMovedOutSourceSlot(const llvm::Value* moved, llvm::Value* slot)
{
        if (moved != nullptr && slot != nullptr) movedOutSourceSlots_[moved] = slot;
    }

llvm::Value* LLVMBackend::FindMovedOutSourceSlot(const llvm::Value* moved) const
{
        const auto found = movedOutSourceSlots_.find(moved);
        return found == movedOutSourceSlots_.end() ? nullptr : found->second;
    }

void LLVMBackend::RegisterMovedOutPtrValue(llvm::Value* value)
{
        // A by-value OWNING STRUCT is the third movable shape (its source is zeroed, exactly as a
        // pointer is nulled), so a '?:' join can score a `move` of one owning.
        if (value == nullptr || (!value->getType()->isPointerTy() && !IsInterfaceFatValue(value)
                                 && !IsOwningValueStructValue(value)))
            return;
        for (llvm::Value* v : movedOutPtrValues_)
            if (v == value) return;
        movedOutPtrValues_.push_back(value);
    }

bool LLVMBackend::IsMovedOutPtrValue(llvm::Value* value) const
{
        if (value == nullptr) return false;
        for (llvm::Value* v : movedOutPtrValues_)
            if (v == value) return true;
        return false;
    }

void LLVMBackend::RegisterBorrowedAddressValue(llvm::Value* value)
{
        if (value == nullptr || !value->getType()->isPointerTy()) return;
        borrowedAddressValues_.insert(value);
    }

void LLVMBackend::NoteSlotReadBorrowValue(const NamedVariable& read, llvm::Value* value)
{
        // Structural refusal of constants: a shared module-level value is never one slot's read.
        if (value == nullptr || !value->getType()->isPointerTy() || llvm::isa<llvm::Constant>(value))
            return;
        const bool movedBorrow = read.IsExplicitMove
            && (read.MayPointToBorrowedAddress || read.PointsToBorrowedAddress);
        if (movedBorrow || (read.TypeAndValue.Pointer && !read.TypeAndValue.IsArrayView
                && FieldHoldsBorrowedAddress(read)))
            slotReadMayBorrowValues_.insert(value);
    }

bool LLVMBackend::IsBorrowedAddressValue(llvm::Value* value) const
{
        if (value == nullptr) return false;
        return borrowedAddressValues_.count(value) != 0;
    }

bool LLVMBackend::TernaryArmIsProvenBorrow(llvm::Value* armValue, llvm::Value* armStorage) const
{
        if (armValue == nullptr || !armValue->getType()->isPointerTy()) return false;
        if (IsBorrowedAddressValue(armValue)) return true;
        if (armStorage == nullptr) return false;
        const NamedVariable* nv = FindVariableByStorage(armStorage);
        if (nv == nullptr) return false;
        // An owning binding is never the borrow side, however its arm VALUE scores in the
        // owning-temp ledgers: `T* p = new T();` reads back as a plain load and owns all the same.
        if (nv->IsOwning || nv->IsNewAllocated || nv->IsOwningStruct || nv->IsOwningString)
            return false;
        return nv->IsBorrowed || nv->IsAliasBorrow || nv->IsRangeForBorrow
            || nv->PointsToBorrowedAddress;
    }

bool LLVMBackend::FieldHoldsBorrowedAddress(const NamedVariable& field) const
{
        // `h.p = &x;` / `a[0] = &x;` recorded the address-of store on the root binding, per path.
        if ((field.FieldName.empty() && !field.IsElementAccess) || field.CallerName.empty()
            || field.MovePathHasDynamicIndex)
            return false;
        const std::string fieldPath = BorrowSlotKey(field);
        if (fieldPath.empty()) return false;
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            const NamedVariable* root = nullptr;
            if (auto* it = frame.FindVisibleLocal(field.CallerName))
                root = &(*it);
            else if (auto* it2 = frame.FindVisibleArgument(field.CallerName);
                it2 != nullptr)
                root = &(*it2);
            if (root == nullptr) continue;
            if (!SlotPathTrackedOn(*root, fieldPath)) return false;
            if (root->BorrowedAddressFields.contains(fieldPath)) return true;
            // A dynamic-index store marked every element of an enclosing array (`arr[*`).
            return SlotPathUnderDynamicMarker(*root, fieldPath);
        }
        return false;
    }

bool LLVMBackend::MoveSourceIsAddressBorrow(const NamedVariable& source) const
{
        if (source.TypeAndValue.IsArrayView || source.TypeAndValue.ElemPointer != 0
            || source.TypeAndValue.ConstArraySize > 0
            || source.TypeAndValue.IsFlexibleArrayMember)
            return false;
        const llvm::Value* storage = source.RarePtrs.get().MoveSourceStorage != nullptr
            ? source.RarePtrs.get().MoveSourceStorage : source.Storage;
        const NamedVariable* live = llvm::isa_and_nonnull<llvm::AllocaInst>(storage)
            ? FindVariableByStorage(storage) : nullptr;
        /*
         * May-borrow facts come first: the owning bits follow the LAST store in walk order, so a
         * branch rebind (`if (c) p = new T();`) leaves them set while the other path still holds
         * `&x`. Every later store retires the fact, so a binding proven owned never reaches here.
         */
        if (source.FieldName.empty() && !source.IsElementAccess && source.MayPointToBorrowedAddress)
            return true;
        if (live != nullptr && live->FieldName.empty() && live->MayPointToBorrowedAddress)
            return true;
        // `move (c ? u : &x)`: the join value itself, before any binding records the fact.
        if (source.FieldName.empty() && !source.IsElementAccess
            && JoinHasBorrowedAddressArm(source.Primary))
            return true;
        if (FieldHoldsBorrowedAddress(source)) return true;
        if (source.IsOwning || source.IsNewAllocated || source.IsOwningStruct
            || source.IsOwningString)
            return false;
        if (source.PointsToBorrowedAddress || IsBorrowedAddressValue(source.Primary)
            || IsProvableNonHeapAddress(source.Primary))
            return true;
        if (llvm::isa_and_nonnull<llvm::AllocaInst>(storage))
        {
            return live != nullptr && !live->IsOwning && !live->IsNewAllocated
                && !live->IsOwningStruct && !live->IsOwningString
                && live->PointsToBorrowedAddress;
        }
        if (llvm::isa_and_nonnull<llvm::GlobalVariable>(storage))
            return globalAssignBorrowedAddress_.count(storage) != 0
                || globalAssignMayBorrowedAddress_.count(storage) != 0;
        return false;
    }

std::pair<bool, bool> LLVMBackend::CopyReadBorrowState(const NamedVariable& source) const
{
        // A field / element slot read (`T* q = h.p;`, `a[0]`) carries the slot's may-borrow fact.
        if (source.TypeAndValue.Pointer && !source.TypeAndValue.IsArrayView
            && FieldHoldsBorrowedAddress(source))
            return {false, true};
        // A `move g` read carries the global only as MoveSourceStorage.
        const llvm::Value* storage = source.Storage != nullptr ? source.Storage
            : source.RarePtrs.get().MoveSourceStorage;
        if (storage == nullptr || !llvm::isa<llvm::GlobalVariable>(storage)
            || !source.FieldName.empty() || source.IsElementAccess
            || !source.TypeAndValue.Pointer || source.TypeAndValue.IsArrayView)
            return {false, false};
        const bool proven = globalAssignBorrowedAddress_.count(storage) != 0;
        return {proven, proven || globalAssignMayBorrowedAddress_.count(storage) != 0};
    }

bool LLVMBackend::JoinHasBorrowedAddressArm(const llvm::Value* joined) const
{
        if (joined == nullptr || !joined->getType()->isPointerTy()) return false;
        for (llvm::Value* arm : JoinArmValues(joined))
        {
            if (arm == nullptr) continue;
            if (const auto* constant = llvm::dyn_cast<llvm::Constant>(arm);
                constant != nullptr && constant->isNullValue())
                continue;
            if (IsBorrowedAddressValue(arm) || IsProvableNonHeapAddress(arm)
                || slotReadMayBorrowValues_.contains(arm))
                return true;
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(arm);
            if (load == nullptr) continue;
            const llvm::Value* slot = load->getPointerOperand();
            if (llvm::isa<llvm::GlobalVariable>(slot))
            {
                if (globalAssignBorrowedAddress_.count(slot) != 0
                    || globalAssignMayBorrowedAddress_.count(slot) != 0)
                    return true;
                continue;
            }
            if (!llvm::isa<llvm::AllocaInst>(slot)) continue;
            const NamedVariable* bound = FindVariableByStorage(slot);
            if (bound != nullptr && bound->FieldName.empty() && bound->TypeAndValue.Pointer
                && !bound->TypeAndValue.IsArrayView && bound->MayPointToBorrowedAddress)
                return true;
        }
        return false;
    }

bool LLVMBackend::LoopSinkSourceMayBorrowAddress(const NamedVariable& live)
{
        return live.FieldName.empty() && !live.IsElementAccess && live.TypeAndValue.Pointer
            && !live.TypeAndValue.IsArrayView && live.MayPointToBorrowedAddress;
    }

void LLVMBackend::NullAliasedUniqueByValueArgs(const std::vector<TypeAndValue>& params,
        const std::vector<NamedVariable>& args, std::vector<llvm::Value*>& operands)
{
        // The callee sees the consumes in argument order (`kk5(u, *pu)` with `pu = &u`): the
        // second operand reads the slot the first consume nulled, so only one owner is built.
        std::vector<std::pair<size_t, llvm::Value*>> consumed;
        for (size_t i = 0; i < params.size() && i < args.size() && i < operands.size(); ++i)
        {
            const TypeAndValue& param = params[i];
            if (param.Pointer || param.IsAlias || param.IsRvalueRef
                || !IsCoreUniqueType(param.TypeName))
                continue;
            llvm::Value* storage = args[i].Storage;
            llvm::Value* operand = operands[i];
            if (storage == nullptr || operand == nullptr || !storage->getType()->isPointerTy()
                || !operand->getType()->isStructTy() || args[i].IsBorrowed
                || args[i].IsAliasBorrow || args[i].MovePathHasDynamicIndex)
                continue;
            const llvm::Value* root = llvm::getUnderlyingObject(storage);
            const bool rootIsSlot = llvm::isa<llvm::AllocaInst>(root)
                || llvm::isa<llvm::GlobalVariable>(root);
            llvm::Value* aliasesEarlier = nullptr;
            for (const auto& [prior, priorStorage] : consumed)
            {
                const llvm::Value* priorRoot = llvm::getUnderlyingObject(priorStorage);
                const bool priorIsSlot = llvm::isa<llvm::AllocaInst>(priorRoot)
                    || llvm::isa<llvm::GlobalVariable>(priorRoot);
                // Two named slots: CheckDuplicateMoveParamSources already decided them.
                if (rootIsSlot && priorIsSlot) continue;
                llvm::Value* same = builder->CreateICmpEQ(priorStorage, storage, "unique.arg.alias");
                aliasesEarlier = aliasesEarlier == nullptr ? same
                    : builder->CreateOr(aliasesEarlier, same);
            }
            if (aliasesEarlier != nullptr)
                operands[i] = builder->CreateSelect(aliasesEarlier,
                    llvm::Constant::getNullValue(operand->getType()), operand, "unique.arg");
            consumed.emplace_back(i, storage);
        }
    }

void LLVMBackend::LogBorrowedMoveSlotError() const
{
        LogError("cannot move a borrowed pointer; move from the owning slot");
    }

bool LLVMBackend::IsUniqueOwningCallResult(const TypeAndValue& result) const
{
        return (result.Pointer && result.IsUnique) || IsCoreUniqueType(result.TypeName);
    }

bool LLVMBackend::ValueIsUniqueCallResult(llvm::Value* value) const
{
        if (value == nullptr || lastUniqueOwningCallResult == nullptr) return false;
        if (value == lastUniqueOwningCallResult) return true;
        // The unique result is spilled to a temp and its pointer field loaded back (`%4 = load`
        // from a GEP of `%2 = alloca unique$S`, `store unique$S %1, %2`). Match that shape only.
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        if (load == nullptr) return false;
        llvm::Value* slot = load->getPointerOperand();
        if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(slot)) slot = gep->getPointerOperand();
        // The call-result spill is an unnamed temp; a named local that stores the same result is not.
        auto* temp = llvm::dyn_cast<llvm::AllocaInst>(slot);
        if (temp == nullptr || temp->hasName()) return false;
        for (llvm::User* user : temp->users())
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                if (store->getValueOperand() == lastUniqueOwningCallResult) return true;
        return false;
    }

void LLVMBackend::LogOwningCallRawBindError(const std::string& destName) const
{
        LogErrorMessage(
            "cannot bind an owning call result to raw pointer '{}' - nothing frees it. Bind it to a "
            "'unique' local, or call '.release()' to take the raw pointer explicitly",
            { destName });
    }

// UNIQRAW: a unique call result that only a comparison or a bool test reads is freed at the end of
// its full expression. Its struct value has no owned-return entry, so spill it and own the slot.
void LLVMBackend::RegisterUniqueCallTempForFullExpr(llvm::Value* value)
{
        // A value already used has another owner (`(u = mk())`).
        if (!IsUnheldUniqueOwner(value) || !value->use_empty()) return;
        auto* record = llvm::cast<llvm::StructType>(value->getType());
        auto* slot = AllocaAtEntry(record, nullptr, "unique.expr.tmp");
        builder->CreateStore(value, slot);
        RegisterOwnedStructTemp(slot, record->getName().str());
}

bool LLVMBackend::IsUnheldUniqueOwner(llvm::Value* value) const
{
        auto* record = value == nullptr ? nullptr : llvm::dyn_cast<llvm::StructType>(value->getType());
        if (record == nullptr) return false;
        // A join of owners and a `move x` are owners too, known by value.
        const bool owner = ValueIsUniqueCallResult(value)
            || (record->hasName() && IsCoreUniqueType(record->getName().str())
                && (FindOwnedReturnEntry(value) != nullptr || IsMovedOutPtrValue(value)));
        return owner && FindArmOwnedSlot(value) == nullptr && !JoinArmsHeldInTemps(value);
}

// `(bool)(c ? mk() : mk())`: the parentheses already gave the joined owner a home, which now owns it.
void LLVMBackend::RegisterTestedJoinHome(llvm::Value* value, llvm::Value* home)
{
        if (home == nullptr || !llvm::isa_and_nonnull<llvm::PHINode>(value) || !IsUnheldUniqueOwner(value)
            || !value->hasOneUse() || IsOwnedStructTempSince(OwnedTempMark{}, home))
            return;
        RegisterOwnedStructTemp(home, llvm::cast<llvm::StructType>(value->getType())->getName().str());
}

bool LLVMBackend::JoinArmsHeldInTemps(const llvm::Value* value) const
{
        const auto* join = llvm::dyn_cast_or_null<llvm::PHINode>(value);
        return join != nullptr && llvm::any_of(join->incoming_values(), [this](const llvm::Value* arm) {
            return FindArmOwnedSlot(arm) != nullptr || JoinArmsHeldInTemps(arm); });
}

// A borrowed result may outlive the full expression, so its receiver temporary can leave the cleanup
// ledger; the result remembers it, and a use that only tests the result puts it back.
void LLVMBackend::NoteBorrowedReceiverTemp(llvm::Value* storage, llvm::Value* result, llvm::Value* resultSlot)
{
        for (const auto& temp : pendingOwnedStructTemps)
        {
            if (temp.Alloca != storage) continue;
            // Only a value computed here names this receiver: a constant is shared by the whole module.
            for (llvm::Value* key : { result, resultSlot == result ? nullptr : resultSlot })
                if (llvm::isa_and_nonnull<llvm::Instruction>(key)) borrowedResultReceivers_[key].push_back(temp);
            break;
        }
}

void LLVMBackend::RegisterTestedReceivers(llvm::Value* value)
{
        // A value already used (`(q = mk()->self())`) is kept by that use.
        if (value == nullptr || borrowedResultReceivers_.empty() || !value->use_empty()) return;
        auto found = borrowedResultReceivers_.find(value);
        if (found == borrowedResultReceivers_.end())
        {
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            if (load == nullptr || !load->getPointerOperand()->hasOneUse()) return;
            found = borrowedResultReceivers_.find(load->getPointerOperand());
            if (found == borrowedResultReceivers_.end()) return;
        }
        for (auto temp : found->second)
        {
            testedReceiverTemps_[temp.Alloca] = true;
            if (IsOwnedStructTempSince(OwnedTempMark{}, temp.Alloca)) continue;
            temp.Block = builder->GetInsertBlock();
            pendingOwnedStructTemps.push_back(temp);
        }
        borrowedResultReceivers_.erase(value);
}

void LLVMBackend::RegisterTestedOwner(llvm::Value* value)
{
        if (value == nullptr) return;
        RegisterUniqueCallTempForFullExpr(value);
        if (value->getType()->isPointerTy() && value->use_empty()) RegisterOwnedPtrTemp(value);
        RegisterTestedCoalesce(value);
        RegisterTestedReceivers(value);
}

void LLVMBackend::RegisterComparedOwner(llvm::Value* value)
{
        // `(g = p ?? mk()) != nullptr`: the stored join belongs to its destination.
        if (value != nullptr && FindNullCoalesceJoin(value) != nullptr && !value->use_empty()) return;
        RegisterOwnedPtrTemp(value);
        RegisterTestedCoalesce(value);
}

void LLVMBackend::RegisterTestedCoalesce(llvm::Value* value)
{
        // A used join was stored (`if (q = p ?? mk())`): its destination decides.
        const NullCoalesceJoin* join = FindNullCoalesceJoin(value);
        if (join == nullptr || join->Fallback.Slot == nullptr || !value->use_empty()) return;
        // An arm already on the ledger is freed once, by that entry.
        llvm::SmallVector<const llvm::Value*, 8> work{ value };
        llvm::SmallPtrSet<const llvm::Value*, 16> seen;
        while (!work.empty())
        {
            const llvm::Value* current = work.pop_back_val();
            if (current == nullptr || !seen.insert(current).second) continue;
            if (std::ranges::any_of(pendingOwnedPtrTemps, [&](const PendingOwnedPtrTemp& temp) {
                    return temp.Value == current || temp.ConditionalSlot == join->Fallback.Slot; })) return;
            for (const llvm::Value* arm : JoinArmValues(current)) work.push_back(arm);
        }
        RegisterDiscardedCoalesceFallback(value);
}

bool LLVMBackend::JoinCarriesFallback(const llvm::Value* value) const
{
        llvm::SmallVector<const llvm::Value*, 8> work{ value };
        llvm::SmallPtrSet<const llvm::Value*, 16> seen;
        while (!work.empty())
        {
            const llvm::Value* current = work.pop_back_val();
            if (current == nullptr || !seen.insert(current).second) continue;
            if (const auto* join = FindNullCoalesceJoin(current); join != nullptr
                && (join->Fallback.Slot != nullptr || JoinHasProvenBorrowedArm(current))) return true;
            for (const llvm::Value* arm : JoinArmValues(current)) work.push_back(arm);
        }
        return false;
}

void LLVMBackend::RegisterMovedBorrowedPtrValue(llvm::Value* value, const std::string& originName)
{
        if (value == nullptr || !value->getType()->isPointerTy()) return;
        for (const auto& e : movedBorrowedPtrValues_)
            if (e.first == value) return;
        movedBorrowedPtrValues_.push_back({ value, originName });
    }

void LLVMBackend::RegisterMovedBorrowedThroughField(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto* v : movedBorrowedThroughFieldValues_)
            if (v == value) return;
        movedBorrowedThroughFieldValues_.push_back(value);
    }

bool LLVMBackend::IsMovedBorrowedThroughField(llvm::Value* value) const
{
        if (value == nullptr) return false;
        for (auto* v : movedBorrowedThroughFieldValues_)
            if (v == value) return true;
        return false;
    }

bool LLVMBackend::IsMovedBorrowedPtrValue(llvm::Value* value, std::string* originOut) const
{
        if (value == nullptr) return false;
        for (const auto& e : movedBorrowedPtrValues_)
            if (e.first == value)
            {
                if (originOut != nullptr) *originOut = e.second;
                return true;
            }
        return false;
    }

void LLVMBackend::ConsumeOwnedNewTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(ownedNewTemps_, [&](const OwnedNewTemp& e) { return e.Value == value; });
        // Adoption wins over any end-of-expression release already registered for the same
        // value (e.g. `u = cond ? new R() : nullptr` after a comparison registered it).
        UnregisterOwnedPtrTemp(value);
    }

void LLVMBackend::UnregisterOwnedPtrTemp(llvm::Value* value, bool throughPhis)
{
        llvm::SmallVector<llvm::Value*, 8> work{ value };
        llvm::SmallPtrSet<llvm::Value*, 16> seen;
        while (!work.empty())
        {
            llvm::Value* current = work.pop_back_val();
            if (current == nullptr || !seen.insert(current).second) continue;
            std::erase_if(pendingOwnedPtrTemps,
                [&](const PendingOwnedPtrTemp& p) { return p.Value == current; });
            if (const auto* join = FindNullCoalesceJoin(current))
                for (const auto& arm : join->Arms) work.push_back(arm.Value);
            else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current); phi && throughPhis)
                for (llvm::Value* in : phi->incoming_values()) work.push_back(in);
        }
}

static const LLVMBackend::NullCoalesceJoin* FindJoinOf(const LLVMBackend* self,
                                                      const llvm::Value* value)
{
        return self->FindNullCoalesceJoin(value);
}

/*
 * Walks `v` back through GEPs, pointer casts, selects and PHIs to the objects it addresses and
 * asks `isTemp` of each. Without `includeSelf`, only an object reached through a GEP counts: the
 * temp pointer itself is an ownership question the adopting sites already answer.
 */
static bool AddressDerivesFromTemp(llvm::Value* v, bool includeSelf,
                                   const std::function<bool(llvm::Value*)>& isTemp,
                                   const LLVMBackend::NullCoalesceJoin* (*findJoin)(
                                       const LLVMBackend*, const llvm::Value*) = nullptr,
                                   const LLVMBackend* backend = nullptr)
{
        if (v == nullptr || !v->getType()->isPointerTy()) return false;
        llvm::SmallVector<std::pair<llvm::Value*, bool>, 8> work{ { v, includeSelf } };
        llvm::SmallPtrSet<llvm::Value*, 16> seen;
        while (!work.empty() && seen.size() < 64)
        {
            auto [cur, interior] = work.pop_back_val();
            if (!seen.insert(cur).second) continue;
            if (interior && isTemp(cur)) return true;
            // A `??` join is a load off its result slot; its ledgered arms are what it addresses.
            if (findJoin != nullptr)
                if (const auto* join = findJoin(backend, cur))
                {
                    for (const auto& arm : join->Arms) work.push_back({ arm.Value, interior });
                    continue;
                }
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(cur))
                work.push_back({ gep->getPointerOperand(), true });
            else if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(cur))
            {
                work.push_back({ sel->getTrueValue(), interior });
                work.push_back({ sel->getFalseValue(), interior });
            }
            else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(cur))
            {
                for (llvm::Value* in : phi->incoming_values()) work.push_back({ in, interior });
            }
            else if (auto* op = llvm::dyn_cast<llvm::Operator>(cur);
                     op != nullptr && (op->getOpcode() == llvm::Instruction::BitCast
                                       || op->getOpcode() == llvm::Instruction::AddrSpaceCast))
                work.push_back({ op->getOperand(0), interior });
        }
        return false;
    }

bool LLVMBackend::PointsIntoOwnedPtrTemp(llvm::Value* v, bool includeSelf, size_t fromIndex) const
{
        return AddressDerivesFromTemp(v, includeSelf, [&](llvm::Value* base) {
            for (size_t i = fromIndex; i < pendingOwnedPtrTemps.size(); ++i)
                if (pendingOwnedPtrTemps[i].Value == base) return true;
            return false;
        });
    }

void LLVMBackend::RecordPtrToIntOfTemp(llvm::Value* intValue, llvm::Value* ptrOperand)
{
        if (intValue == nullptr || ptrOperand == nullptr) return;
        if (AddressDerivesFromTemp(ptrOperand, /*includeSelf*/ true, [&](llvm::Value* base) {
                for (const auto& p : pendingOwnedPtrTemps)
                    if (p.Value == base) return true;
                return false;
            }))
            ptrToIntOfTemps_.push_back({ intValue, ptrOperand });
    }

/*
 * An integer address escapes unless every use is a compare, possibly after integer widening or
 * narrowing. Reaching `keep` (the value a return or a join carries on) is an escape too.
 */
static bool IntAddressEscapes(llvm::Value* intValue, llvm::Value* keep)
{
        llvm::SmallVector<llvm::Value*, 8> work{ intValue };
        llvm::SmallPtrSet<llvm::Value*, 16> seen;
        while (!work.empty())
        {
            llvm::Value* cur = work.pop_back_val();
            if (!seen.insert(cur).second) continue;
            if (cur == keep || seen.size() > 64) return true;
            for (llvm::User* user : cur->users())
            {
                if (llvm::isa<llvm::ICmpInst>(user)) continue;
                auto* cast = llvm::dyn_cast<llvm::CastInst>(user);
                if (cast != nullptr && cast->getType()->isIntegerTy()
                    && (llvm::isa<llvm::TruncInst>(cast) || llvm::isa<llvm::ZExtInst>(cast)
                        || llvm::isa<llvm::SExtInst>(cast)))
                {
                    work.push_back(cast);
                    continue;
                }
                return true;
            }
        }
        return false;
    }

void LLVMBackend::ClaimIntLaunderedPtrTemps(size_t fromIndex, llvm::Value* keep)
{
        for (const auto& [intValue, ptr] : ptrToIntOfTemps_)
            if (IntAddressEscapes(intValue, keep))
                ClaimOwnedPtrTempsUnder(ptr, /*includeSelf*/ true, fromIndex);
    }

void LLVMBackend::ClaimOwnedPtrTempsUnder(llvm::Value* v, bool includeSelf, size_t fromIndex)
{
        if (v == nullptr || !v->getType()->isPointerTy()) return;
        for (size_t i = fromIndex; i < pendingOwnedPtrTemps.size(); )
        {
            llvm::Value* temp = pendingOwnedPtrTemps[i].Value;
            if (pendingOwnedPtrTemps[i].ConditionalSlot == nullptr && temp != nullptr
                && AddressDerivesFromTemp(v, includeSelf,
                    [&](llvm::Value* base) { return base == temp; }, FindJoinOf, this))
            {
                addrClaimedPtrTemps_.push_back(temp);
                pendingOwnedPtrTemps.erase(pendingOwnedPtrTemps.begin() + i);
                continue;
            }
            ++i;
        }
    }

bool LLVMBackend::AddressIntoStatementPtrTemp(llvm::Value* v) const
{
        if (v != nullptr && std::find(addrIntoTempValues_.begin(), addrIntoTempValues_.end(), v)
            != addrIntoTempValues_.end())
            return true;
        return AddressDerivesFromTemp(v, /*includeSelf*/ false, [&](llvm::Value* base) {
            if (std::find(addrIntoTempValues_.begin(), addrIntoTempValues_.end(), base)
                != addrIntoTempValues_.end())
                return true;
            if (std::find(addrClaimedPtrTemps_.begin(), addrClaimedPtrTemps_.end(), base)
                != addrClaimedPtrTemps_.end())
                return true;
            for (const auto& p : pendingOwnedPtrTemps)
                if (p.Value == base) return true;
            return false;
        }, FindJoinOf, this);
    }

bool LLVMBackend::IsInsertBlockLive() const
{
        auto* b = builder->GetInsertBlock();
        return b != nullptr && cflat_llvm::GetTerminatorOrNull(b) == nullptr;
    }

/*
 * Dominance over a CFG that may still be being built. `bb` dominates `curBlock` exactly when
 * `curBlock` is unreachable from entry once `bb` is removed; a terminator-less block has no
 * successors (llvm::predecessors only yields terminator users). Searched BACKWARD from
 * `curBlock` so the cost is local to the statement, not the function: a dominated block
 * exhausts the region between `bb` and `curBlock`, and an undominated one soon reaches entry
 * or a block on `bb`'s single-predecessor chain (each such block dominates `bb`, so reaching
 * it avoiding `bb` is a path from entry). A forward walk from entry plus a whole-function
 * DominatorTree rebuild per flush made one large `main` quadratic (test_cpp_interop 80 -> 490 s).
 * Divergence from DominatorTree: only when `bb` and `curBlock` are both unreachable (dead code).
 */
static bool DominatesInPartialCfg(llvm::BasicBlock* bb, llvm::BasicBlock* curBlock)
{
        llvm::Function* fn = curBlock->getParent();
        llvm::BasicBlock* entry = &fn->getEntryBlock();
        if (bb == entry) return true;
        // Witnesses: the nearest single-predecessor ancestors of `bb`; capped, early exit only.
        llvm::SmallPtrSet<llvm::BasicBlock*, 16> above;
        llvm::BasicBlock* p = bb->getSinglePredecessor();
        for (int i = 0; i < 64 && p != nullptr && p != bb && p->getParent() == fn
                        && above.insert(p).second; ++i)
            p = p->getSinglePredecessor();
        llvm::SmallPtrSet<llvm::BasicBlock*, 32> seen;
        llvm::SmallVector<llvm::BasicBlock*, 32> work{ curBlock };
        seen.insert(curBlock);
        while (!work.empty())
        {
            llvm::BasicBlock* n = work.pop_back_val();
            if (n == entry || above.contains(n)) return false;
            for (llvm::BasicBlock* pred : llvm::predecessors(n))
                if (pred != bb && pred->getParent() == fn && seen.insert(pred).second)
                    work.push_back(pred);
        }
        return true;
    }

bool LLVMBackend::OwnedTempDominatesHere(llvm::BasicBlock* bb, llvm::BasicBlock* curBlock,
                                std::optional<llvm::DominatorTree>& dt) const
{
        (void)dt;
        if (bb == nullptr || curBlock == nullptr) return false;
        if (bb == curBlock) return true;
        if (bb->getParent() != curBlock->getParent()) return false;
        return DominatesInPartialCfg(bb, curBlock);
    }

void LLVMBackend::EmitOwnedStringTempFree(llvm::Value* value)
{
        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (value == nullptr || strTy == nullptr || value->getType() != strTy) return;
        EnsureStringDtorRegistered();
        auto it = dataStructures.find("string");
        if (it == dataStructures.end() || it->second.Destructor == nullptr) return;
        // The destructor takes a string*; spill the SSA value to an entry-block
        // alloca (never a loop body - see AllocaAtEntry) and free through it.
        auto* tmp = AllocaAtEntry(strTy, nullptr, "concat.tmp");
        builder->CreateStore(value, tmp);
        builder->CreateCall(it->second.Destructor->getFunctionType(),
                            it->second.Destructor, { tmp });
    }

void LLVMBackend::FlushOwnedStringTemps()
{
        if (pendingOwnedStringTemps.empty()) return;

        auto* curBlock = builder->GetInsertBlock();
        if (IsInsertBlockLive())
        {
            std::optional<llvm::DominatorTree> domTree;
            for (auto& [value, bb] : pendingOwnedStringTemps)
            {
                if (value == nullptr || !OwnedTempDominatesHere(bb, curBlock, domTree)) continue; // dominance safety
                EmitOwnedStringTempFree(value);
            }
        }
        pendingOwnedStringTemps.clear();
    }

void LLVMBackend::RegisterOwnedClosureTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        pendingOwnedClosureTemps.emplace_back(value, builder->GetInsertBlock());
    }

void LLVMBackend::UnregisterOwnedClosureTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(pendingOwnedClosureTemps,
            [&](const std::pair<llvm::Value*, llvm::BasicBlock*>& e) { return e.first == value; });
    }

bool LLVMBackend::IsOwnedTempValue(const NamedVariable& arg) const
{
        auto* value = arg.Primary;
        if (value != nullptr)
        {
            for (const auto& e : pendingOwnedStringTemps)
                if (e.first == value) return true;
            if (IsOwnedClosureTemp(value)) return true;
        }
        for (const auto& e : pendingOwnedStructTemps)
            if ((e.Alloca == arg.Storage && arg.Storage != nullptr) || (value != nullptr && e.Alloca == value))
                return true;
        return false;
    }

bool LLVMBackend::IsOwnedStructTempSince(const OwnedTempMark& mark, llvm::Value* alloca) const
{
        if (alloca == nullptr) return false;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
            if (pendingOwnedStructTemps[i].Alloca == alloca) return true;
        return false;
    }

bool LLVMBackend::IsFieldOfOwnedStructTemp(const llvm::Value* storage,
                                          const llvm::Value* fieldValue) const
{
        auto isOwnedSlot = [&](const llvm::Value* value) {
            return std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [&](const PendingOwnedStructTemp& e) { return e.Alloca == value; });
        };
        // TERNARY3: a `?:` storage join whose every arm is an owned temporary (a mixed lvalue /
        // prvalue join copies its lvalue arm into one) is a temporary, nested joins included.
        std::function<bool(const llvm::PHINode*, int)> allArmsOwned = [&](const llvm::PHINode* join, int depth) {
            if (depth > 8 || join->getNumIncomingValues() == 0) return false;
            for (const llvm::Value* incoming : join->incoming_values())
            {
                if (const auto* nested = llvm::dyn_cast<llvm::PHINode>(incoming))
                {
                    if (!allArmsOwned(nested, depth + 1)) return false;
                }
                else if (!llvm::isa<llvm::AllocaInst>(incoming) || !isOwnedSlot(incoming))
                    return false;
            }
            return true;
        };
        std::vector<std::pair<const llvm::Value*, bool>> work{ { storage, false } };
        llvm::SmallPtrSet<const llvm::Value*, 16> seenDirect;
        llvm::SmallPtrSet<const llvm::Value*, 16> seenGep;
        while (!work.empty())
        {
            auto [base, throughGep] = work.back();
            work.pop_back();
            if (base == nullptr) continue;
            auto& seen = throughGep ? seenGep : seenDirect;
            if (!seen.insert(base).second) continue;
            if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(base))
                work.emplace_back(field->getPointerOperand(), true);
            // A PHI may join a named object with a temp; moving from it would empty the named one.
            else if (auto* join = llvm::dyn_cast<llvm::PHINode>(base))
            {
                if (throughGep && allArmsOwned(join, 0)) return true;
                // `mk()?.c`: the field of a temporary, or the default object, a temporary as well.
                if (IsNullConditionalPlace(join)) work.emplace_back(join->getIncomingValue(0), throughGep);
            }
            else if (auto* cast = llvm::dyn_cast<llvm::BitCastInst>(base))
                work.emplace_back(cast->getOperand(0), throughGep);
            else if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(base))
            {
                const bool subobject = throughGep
                    || (fieldValue != nullptr
                        && alloca->getAllocatedType() != fieldValue->getType());
                if (subobject)
                    for (const auto& e : pendingOwnedStructTemps)
                        if (e.Alloca == alloca) return true;
            }
        }
        return false;
    }

void LLVMBackend::EmitReplacementDestructor(llvm::Function* dtor, llvm::Value* destination,
                                           const std::string& typeName)
{
        if (dtor == nullptr) return;
        llvm::Value* base = destination;
        std::vector<llvm::GetElementPtrInst*> destinationPath;
        while (true)
        {
            if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(base))
            {
                destinationPath.push_back(gep);
                base = gep->getPointerOperand();
            }
            else if (auto* cast = llvm::dyn_cast<llvm::BitCastInst>(base))
                base = cast->getOperand(0);
            else
                break;
        }
        auto savedTemps = pendingOwnedStructTemps;
        auto savedPartial = unwindPartial_;
        if (base != destination)
        {
            const size_t erasedTemps = std::erase_if(pendingOwnedStructTemps,
                [&](const auto& temp) { return temp.Alloca == base; });
            const size_t erasedPartial = std::erase_if(unwindPartial_,
                [&](const auto& entry) { return entry.V == base; });
            const size_t erasedPathPartial = std::erase_if(unwindPartial_, [&](const auto& entry)
            {
                return std::ranges::any_of(destinationPath,
                    [&](const auto* gep) { return entry.V == gep; });
            });
            const size_t erasedPathTemps = std::erase_if(pendingOwnedStructTemps, [&](const auto& temp)
            {
                return std::ranges::any_of(destinationPath,
                    [&](const auto* gep) { return temp.Alloca == gep; });
            });
            if (erasedTemps != 0 || erasedPartial != 0
                || erasedPathPartial != 0 || erasedPathTemps != 0)
            {
                auto typeNameFor = [&](llvm::Type* type) -> std::string
                {
                    while (auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(type))
                        type = arrayTy->getElementType();
                    auto* structTy = llvm::dyn_cast<llvm::StructType>(type);
                    if (structTy == nullptr || !structTy->hasName()) return {};
                    const std::string name = structTy->getName().str();
                    return dataStructures.contains(name) ? name : std::string{};
                };
                auto sameSlot = [](llvm::Value* left, llvm::Value* right)
                {
                    if (left == right) return true;
                    auto* leftGep = llvm::dyn_cast<llvm::GetElementPtrInst>(left);
                    auto* rightGep = llvm::dyn_cast<llvm::GetElementPtrInst>(right);
                    if (leftGep == nullptr || rightGep == nullptr
                        || leftGep->getPointerOperand() != rightGep->getPointerOperand()
                        || leftGep->getSourceElementType() != rightGep->getSourceElementType()
                        || leftGep->getNumIndices() != rightGep->getNumIndices()) return false;
                    return std::equal(leftGep->idx_begin(), leftGep->idx_end(), rightGep->idx_begin());
                };
                for (auto it = destinationPath.rbegin(); it != destinationPath.rend(); ++it)
                {
                    llvm::GetElementPtrInst* gep = *it;
                    llvm::Type* sourceTy = gep->getSourceElementType();
                    llvm::Value* parent = gep->getPointerOperand();
                    if (auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(sourceTy))
                    {
                        if (gep->getNumIndices() != 2) continue;
                        auto* index = llvm::dyn_cast<llvm::ConstantInt>(gep->idx_end()[-1]);
                        const std::string elementTypeName = typeNameFor(arrayTy->getElementType());
                        if (index == nullptr || elementTypeName.empty()
                            || !HasNonTrivialDestructor(elementTypeName)) continue;
                        for (uint64_t i = 0; i < arrayTy->getNumElements(); ++i)
                        {
                            if (i == index->getZExtValue()) continue;
                            llvm::Value* sibling = builder->CreateInBoundsGEP(arrayTy, parent,
                                { builder->getInt32(0), builder->getInt32(i) },
                                "replacement.sibling");
                            if (std::ranges::any_of(unwindPartial_, [&](const auto& entry)
                                { return sameSlot(entry.V, sibling); })) continue;
                            unwindPartial_.push_back({ UnwindPartialEntry::Kind::Slot,
                                sibling, elementTypeName, builder->GetInsertBlock()->getParent() });
                        }
                    }
                    else if (auto* structTy = llvm::dyn_cast<llvm::StructType>(sourceTy))
                    {
                        if (gep->getNumIndices() != 2) continue;
                        auto* first = llvm::dyn_cast<llvm::ConstantInt>(gep->idx_begin()[0]);
                        auto* index = llvm::dyn_cast<llvm::ConstantInt>(gep->idx_begin()[1]);
                        if (first == nullptr || !first->isZero() || index == nullptr) continue;
                        for (uint64_t i = 0; i < structTy->getNumElements(); ++i)
                        {
                            if (i == index->getZExtValue()) continue;
                            const TypeAndValue* field = FindDeclaredFieldOfStructType(structTy, i);
                            if (field == nullptr || field->TypeName.empty()
                                || !HasNonTrivialDestructor(field->TypeName)) continue;
                            llvm::Value* sibling = builder->CreateInBoundsGEP(structTy, parent,
                                { builder->getInt32(0), builder->getInt32(i) },
                                "replacement.sibling");
                            // An array-typed sibling field registers every element (nested arrays
                            // flattened), each as a slot of the field's element type.
                            std::vector<llvm::Value*> slots{ sibling };
                            for (llvm::Type* slotTy = structTy->getElementType(i);
                                 auto* fieldArrayTy = llvm::dyn_cast<llvm::ArrayType>(slotTy);
                                 slotTy = fieldArrayTy->getElementType())
                            {
                                std::vector<llvm::Value*> elements;
                                for (llvm::Value* slot : slots)
                                    for (uint64_t e = 0; e < fieldArrayTy->getNumElements(); ++e)
                                        elements.push_back(builder->CreateInBoundsGEP(fieldArrayTy, slot,
                                            { builder->getInt32(0), builder->getInt32(e) },
                                            "replacement.sibling"));
                                slots = std::move(elements);
                            }
                            for (llvm::Value* slot : slots)
                            {
                                if (std::ranges::any_of(unwindPartial_, [&](const auto& entry)
                                    { return sameSlot(entry.V, slot); })) continue;
                                unwindPartial_.push_back({ UnwindPartialEntry::Kind::Slot,
                                    slot, field->TypeName, builder->GetInsertBlock()->getParent() });
                            }
                        }
                    }
                }
            }
        }
        const auto* symbol = FindSymbolForFunction(dtor);
        const auto cxxNoexcept = cxxNoexceptByFunction_.find(dtor);
        const CxxClassInfo* cxxInfo = GetCxxClassInfo(typeName);
        const bool isNoexcept = cxxNoexcept != cxxNoexceptByFunction_.end()
            ? cxxNoexcept->second : symbol != nullptr ? symbol->IsNoexcept
            : cxxInfo != nullptr && cxxInfo->hasDtor && cxxInfo->destructor.isNoexcept;
        const bool mayUnwind = !isNoexcept && !dtor->doesNotThrow();
        CreateCallOrInvoke(dtor->getFunctionType(), dtor, { destination }, mayUnwind);
        pendingOwnedStructTemps = std::move(savedTemps);
        unwindPartial_ = std::move(savedPartial);
}

bool LLVMBackend::IsOwnedClosureTemp(llvm::Value* value) const
{
        for (const auto& e : pendingOwnedClosureTemps)
            if (e.first == value) return true;
        return false;
    }

void LLVMBackend::EmitOwnedClosureTempFree(llvm::Value* value)
{
        auto* closureTy = GetClosureFatPtrType();
        if (value == nullptr || closureTy == nullptr || value->getType() != closureTy) return;
        auto* dtor = GetOrCreateFullDestructor("__closure_fat_ptr");
        if (dtor == nullptr) return;
        // The dtor takes a __closure_fat_ptr*; spill the SSA value to an entry-block
        // alloca (never a loop body - see AllocaAtEntry) and free through it.
        auto* tmp = AllocaAtEntry(closureTy, nullptr, "closure.tmp");
        builder->CreateStore(value, tmp);
        builder->CreateCall(dtor->getFunctionType(), dtor, { tmp });
    }

void LLVMBackend::FlushOwnedClosureTemps()
{
        if (pendingOwnedClosureTemps.empty()) return;

        auto* curBlock = builder->GetInsertBlock();
        if (IsInsertBlockLive())
        {
            {
                std::optional<llvm::DominatorTree> domTree;
                for (auto& [value, bb] : pendingOwnedClosureTemps)
                {
                    if (value == nullptr || !OwnedTempDominatesHere(bb, curBlock, domTree)) continue; // dominance safety
                    EmitOwnedClosureTempFree(value);
                }
            }
        }
        pendingOwnedClosureTemps.clear();
    }

void LLVMBackend::RegisterOwnedStructTemp(llvm::Value* alloca, const std::string& typeName)
{
        if (alloca == nullptr || typeName.empty()) return;
        pendingOwnedStructTemps.push_back({ alloca, typeName, builder->GetInsertBlock() });
    }

void LLVMBackend::RegisterOwnedStructTemp(llvm::Value* alloca, const std::string& typeName,
                                          llvm::Value* liveFlag)
{
        if (alloca == nullptr || typeName.empty()) return;
        pendingOwnedStructTemps.push_back({ alloca, typeName, builder->GetInsertBlock(), liveFlag });
    }

// A block that only runs while an exception passes through: a cleanup pad or a step of its releases.
static bool IsUnwindCleanupBlock(const llvm::BasicBlock* block)
{
        for (unsigned steps = 0; block != nullptr && steps < 16; ++steps)
        {
            if (const llvm::LandingPadInst* pad = block->getLandingPadInst())
                return pad->isCleanup() && pad->getNumClauses() == 0;
            block = llvm::pred_empty(block) ? nullptr : *llvm::pred_begin(block);
        }
        return false;
}

void LLVMBackend::RegisterOwnedArgumentTemp(llvm::Value* alloca, const std::string& typeName,
                                            const llvm::Value* made)
{
        RegisterOwnedStructTemp(alloca, typeName);
        const auto* origin = llvm::dyn_cast_or_null<llvm::Instruction>(made);
        const llvm::BasicBlock* block = builder->GetInsertBlock();
        const size_t last = pendingOwnedStructTemps.size() - 1;
        if (pendingOwnedStructTemps.empty() || pendingOwnedStructTemps[last].Alloca != alloca) return;
        const auto* read = llvm::dyn_cast_or_null<llvm::LoadInst>(origin);
        pendingOwnedStructTemps[last].FilledAtCall = read == nullptr || read->getPointerOperand() != alloca;
        pendingOwnedStructTemps[last].Made = origin;
        if (origin == nullptr || last == 0) return;
        llvm::SmallPtrSet<const llvm::Value*, 8> copied, copiedSince;
        // No more entries than walked instructions can be younger than `made`.
        for (size_t i = last > 512 ? last - 512 : 0; i < last; ++i)
            if (pendingOwnedStructTemps[i].FilledAtCall) copied.insert(pendingOwnedStructTemps[i].Made);
        // A slot whose every use follows `made` was created after it. The walk back crosses the blocks an
        // argument in between opened (a `?:`, the continuation of an invoke).
        llvm::SmallDenseMap<const llvm::Value*, unsigned, 16> usesSince;
        llvm::SmallSetVector<const llvm::BasicBlock*, 8> blocks;
        blocks.insert(block);
        unsigned steps = 0;
        bool reached = false;
        for (size_t i = 0; i < blocks.size(); ++i)
        {
            const llvm::BasicBlock* walked = blocks[i];
            const llvm::Instruction* at = walked->empty() ? nullptr : &walked->back();
            for (; at != nullptr && at != origin; at = at->getPrevNode())
            {
                if (++steps > 512) return;
                if (copied.contains(at)) copiedSince.insert(at);
                for (const llvm::Value* operand : at->operands())
                    if (llvm::isa<llvm::AllocaInst>(operand)) ++usesSince[operand];
            }
            if (at == origin) reached = true;
            else blocks.insert(llvm::pred_begin(walked), llvm::pred_end(walked));
        }
        if (!reached) return;
        const auto createdSince = [&](const PendingOwnedStructTemp& temp) {
            if (temp.FilledAtCall) return copiedSince.contains(temp.Made);
            const unsigned since = usesSince.lookup(temp.Alloca);
            if (since == 0 || !blocks.contains(temp.Block)) return false;
            unsigned unwinding = 0;
            for (const llvm::User* user : temp.Alloca->users())
                if (const auto* at = llvm::dyn_cast<llvm::Instruction>(user);
                    at != nullptr && !blocks.contains(at->getParent()) && IsUnwindCleanupBlock(at->getParent()))
                    ++unwinding;
            return since + unwinding == temp.Alloca->getNumUses();
        };
        size_t to = last;
        while (to > 0 && createdSince(pendingOwnedStructTemps[to - 1])) --to;
        std::rotate(pendingOwnedStructTemps.begin() + static_cast<std::ptrdiff_t>(to),
            pendingOwnedStructTemps.end() - 1, pendingOwnedStructTemps.end());
    }

void LLVMBackend::SetNullConditionalBuiltFlag(llvm::AllocaInst* slot, llvm::AllocaInst* flag)
{
        slot->setMetadata("cflat.cxx.nc.built", llvm::MDNode::get(*context, {}));
        nullConditionalBuiltFlags_[slot] = flag;
    }

void LLVMBackend::NoteAdoptedNullConditionalSlot(llvm::Value* slot, const llvm::Value* dest)
{
        auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(slot);
        if (alloca == nullptr) return;
        // What `slot` had itself adopted moves on with it: one `?:` arm retargets into the other's slot.
        for (auto& [adoptedInto, flag] : adoptedNullConditionalFlags_)
            if (adoptedInto == alloca) adoptedInto = dest;
        if (alloca->getMetadata("cflat.cxx.nc.built") == nullptr) return;
        if (auto it = nullConditionalBuiltFlags_.find(alloca); it != nullConditionalBuiltFlags_.end())
            adoptedNullConditionalFlags_.push_back({ dest, it->second });
    }

llvm::AllocaInst* LLVMBackend::TakeNullConditionalJoinFlag(size_t mark, llvm::BasicBlock* branchBlock,
                                                           llvm::AllocaInst* joinSlot)
{
        if (adoptedNullConditionalFlags_.size() <= mark || branchBlock == nullptr) return nullptr;
        llvm::AllocaInst* flag = nullptr;
        std::vector<llvm::AllocaInst*> merged;
        for (size_t i = mark; i < adoptedNullConditionalFlags_.size(); ++i)
        {
            auto [dest, other] = adoptedNullConditionalFlags_[i];
            if (dest != joinSlot || std::find(merged.begin(), merged.end(), other) != merged.end()) continue;
            if (flag == nullptr) flag = other;
            else other->replaceAllUsesWith(flag);
            merged.push_back(other);
        }
        adoptedNullConditionalFlags_.resize(mark);
        auto* terminator = cflat_llvm::GetTerminatorOrNull(branchBlock);
        if (flag == nullptr || terminator == nullptr) return nullptr;
        // Built unless an arm takes a `?.` null path, so the arms need no store of their own.
        llvm::IRBuilderBase::InsertPointGuard guard(*builder);
        builder->SetInsertPoint(terminator);
        builder->CreateStore(builder->getInt1(true), flag);
        SetNullConditionalBuiltFlag(joinSlot, flag);
        return flag;
    }

void LLVMBackend::RegisterOwnedCxxParamTempAt(llvm::Value* alloca, const std::string& typeName,
                                              size_t index, llvm::Value* liveFlag)
{
        if (alloca == nullptr || typeName.empty()) return;
        index = std::min(index, pendingOwnedStructTemps.size());
        pendingOwnedStructTemps.insert(pendingOwnedStructTemps.begin() + static_cast<long>(index),
            { alloca, typeName, builder->GetInsertBlock(), liveFlag });
    }

void LLVMBackend::DestroyMovedCxxArgSourceTemp(llvm::Value* source, llvm::Value* destination)
{
        if (source == nullptr || destination == nullptr || source == destination) return;
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(source))
        {
            std::vector<size_t> sourceSlots;
            std::string typeName;
            std::vector<llvm::PHINode*> visited;
            // Nested conditionals: walk PHI-of-PHI down to the leaf ledger slots.
            std::function<bool(llvm::PHINode*)> collectLeaves = [&](llvm::PHINode* node) -> bool {
                if (node->getNumIncomingValues() == 0) return false;
                if (std::find(visited.begin(), visited.end(), node) != visited.end()) return true;
                visited.push_back(node);
                for (unsigned i = 0; i < node->getNumIncomingValues(); ++i)
                {
                    llvm::Value* incoming = node->getIncomingValue(i);
                    if (auto* inner = llvm::dyn_cast<llvm::PHINode>(incoming))
                    {
                        if (!collectLeaves(inner)) return false;
                        continue;
                    }
                    auto it = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                        [&](const PendingOwnedStructTemp& temp) {
                            return temp.Alloca == incoming && temp.Alloca != nullptr
                                && temp.ArrayCount == 0 && IsCxxRecord(temp.TypeName);
                        });
                    if (it == pendingOwnedStructTemps.end()) return false;
                    if (typeName.empty()) typeName = it->TypeName;
                    else if (typeName != it->TypeName) return false;
                    sourceSlots.push_back(static_cast<size_t>(it - pendingOwnedStructTemps.begin()));
                }
                return true;
            };
            const bool allIncomingAreOwnedTemps = collectLeaves(phi);
            if (allIncomingAreOwnedTemps)
            {
                PendingOwnedStructTemp movedSource{ source, typeName, builder->GetInsertBlock() };
                EmitOwnedStructTempFree(movedSource);
                for (size_t slot : sourceSlots) pendingOwnedStructTemps[slot].Alloca = nullptr;
                return;
            }
        }
        auto it = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
            [&](const PendingOwnedStructTemp& temp) {
                return temp.Alloca == source && temp.Alloca != nullptr && temp.ArrayCount == 0
                    && IsCxxRecord(temp.TypeName);
            });
        if (it == pendingOwnedStructTemps.end()) return;
        std::optional<llvm::DominatorTree> domTree;
        if (!OwnedTempDominatesHere(it->Block, builder->GetInsertBlock(), domTree)) return;
        const auto temp = *it;
        EmitOwnedStructTempFree(temp);
        if (temp.LiveFlag != nullptr) builder->CreateStore(builder->getFalse(), temp.LiveFlag);
        it->Alloca = nullptr;
    }

void LLVMBackend::RegisterOwnedBraceListTemp(llvm::Value* array, const std::string& typeName,
                                             uint64_t count)
{
        if (array == nullptr || typeName.empty() || count == 0) return;
        pendingOwnedStructTemps.push_back({ array, typeName, builder->GetInsertBlock(), nullptr, count });
    }

// The temps of a full expression, by-value argument slots included, die in reverse order of creation.
template <class Temp>
static void ReverseFullExprTemps(std::vector<Temp>& temps, size_t from)
{
        if (from < temps.size()) std::reverse(temps.begin() + static_cast<std::ptrdiff_t>(from), temps.end());
    }

std::vector<LLVMBackend::PendingOwnedStructTemp> LLVMBackend::HoistBraceListTempsSince(
    const OwnedTempMark& mark, llvm::BasicBlock* hoistTo)
{
        std::vector<PendingOwnedStructTemp> hoisted;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); )
        {
            auto& t = pendingOwnedStructTemps[i];
            if (t.ArrayCount != 0 && HoistOwnedStructTempTo(t, hoistTo))
            {
                hoisted.push_back(t);
                pendingOwnedStructTemps.erase(pendingOwnedStructTemps.begin() + static_cast<long>(i));
                continue;
            }
            ++i;
        }
        return hoisted;
    }

void LLVMBackend::RegisterAliasReturnTempSlot(llvm::Value* result, llvm::Value* slot,
                                               std::vector<llvm::Value*> ancestors, const std::string& callee,
                                               std::vector<std::pair<llvm::Value*, llvm::Value*>> ancestorOwners)
{
        if (result == nullptr || slot == nullptr) return;
        aliasReturnTempSlots_.push_back({ result, slot, std::move(ancestors), callee, std::move(ancestorOwners) });
    }

bool LLVMBackend::IsAliasReturnResult(llvm::Value* value, std::string* callee) const
{
        if (value == nullptr) return false;
        std::unordered_set<llvm::Value*> visited;
        std::function<bool(llvm::Value*)> containsAliasResult;
        containsAliasResult = [&](llvm::Value* current) -> bool {
            if (current == nullptr || !visited.insert(current).second) return false;
            llvm::Value* through = nullptr;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(current))
                through = load->getPointerOperand();
            for (const auto& entry : aliasReturnTempSlots_)
            {
                if (entry.Result != current && entry.Result != through) continue;
                if (callee != nullptr) *callee = entry.Callee;
                return true;
            }

            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                for (llvm::Value* incoming : phi->incoming_values())
                    if (containsAliasResult(incoming)) return true;
            }
            else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                return containsAliasResult(select->getTrueValue())
                    || containsAliasResult(select->getFalseValue());
            }
            else if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(current))
            {
                return containsAliasResult(insert->getInsertedValueOperand())
                    || containsAliasResult(insert->getAggregateOperand());
            }
            else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(current))
                return containsAliasResult(extract->getAggregateOperand());
            else if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
                return containsAliasResult(gep->getPointerOperand());
            else if (auto* cast = llvm::dyn_cast<llvm::CastInst>(current))
                return containsAliasResult(cast->getOperand(0));
            return false;
        };
        return containsAliasResult(value);
}

bool LLVMBackend::IsAliasReturnTempResult(llvm::Value* value, std::string* callee) const
{
        if (!IsAliasReturnResult(value, callee)) return false;
        llvm::Value* through = nullptr;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value)) through = load->getPointerOperand();
        auto isPendingTemp = [this](llvm::Value* slot) {
            return std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [slot](const PendingOwnedStructTemp& pending) { return pending.Alloca == slot; });
        };
        for (const auto& entry : aliasReturnTempSlots_)
        {
            if (entry.Result != value && entry.Result != through) continue;
            if (isPendingTemp(entry.Slot)) return true;
            for (auto* ancestor : entry.AncestorSlots)
                if (isPendingTemp(ancestor)) return true;
        }
        return false;
    }

bool LLVMBackend::AdoptAliasReturnTemps(llvm::Value* aliasStorage, NamedVariable& owner)
{
        if (aliasStorage == nullptr || owner.Storage == nullptr || builder == nullptr) return false;
        std::vector<llvm::Value*> values{ aliasStorage };
        for (size_t i = 0; i < values.size(); ++i)
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(values[i]))
                for (llvm::Value* incoming : phi->incoming_values())
                    if (std::find(values.begin(), values.end(), incoming) == values.end())
                        values.push_back(incoming);

        llvm::Value* ownsSelectedTemp = builder->getInt1(false);
        bool found = false;
        for (const auto& entry : aliasReturnTempSlots_)
        {
            if (std::find(values.begin(), values.end(), entry.Result) == values.end()) continue;
            auto* slot = entry.Slot;
            auto temp = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [slot](const PendingOwnedStructTemp& entry) { return entry.Alloca == slot; });
            if (temp == pendingOwnedStructTemps.end() && entry.AncestorOwners.empty()) continue;
            auto* selected = builder->CreateICmpEQ(aliasStorage, slot, "aliasret.temp.selected");
            if (temp != pendingOwnedStructTemps.end())
            {
                ownsSelectedTemp = builder->CreateOr(ownsSelectedTemp, selected);
                llvm::Value* live = temp->LiveFlag != nullptr
                    ? static_cast<llvm::Value*>(builder->CreateLoad(
                        builder->getInt1Ty(), temp->LiveFlag, "aliasret.temp.live"))
                    : static_cast<llvm::Value*>(builder->getInt1(true));
                auto* cleanup = builder->CreateAnd(live,
                    builder->CreateICmpNE(aliasStorage, slot, "aliasret.temp.unselected"));
                if (temp->LiveFlag == nullptr)
                    temp->LiveFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr, "aliasret.temp.owner");
                builder->CreateStore(cleanup, temp->LiveFlag);
            }
            // The local owns an ancestor temp only when this slot is selected AND that temp's value
            // flowed into the slot on this run; a named inner source (f(f(a))) stays a borrow.
            for (const auto& [ancestorSlot, fromFlag] : entry.AncestorOwners)
            {
                auto ancestor = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                    [ancestorSlot](const PendingOwnedStructTemp& pending) {
                        return pending.Alloca == ancestorSlot;
                    });
                if (ancestor == pendingOwnedStructTemps.end()) continue;
                auto* taken = builder->CreateAnd(selected,
                    builder->CreateLoad(builder->getInt1Ty(), fromFlag, "aliasret.ancestor.from"),
                    "aliasret.ancestor.taken");
                ownsSelectedTemp = builder->CreateOr(ownsSelectedTemp, taken);
                llvm::Value* ancestorLive = ancestor->LiveFlag != nullptr
                    ? static_cast<llvm::Value*>(builder->CreateLoad(
                        builder->getInt1Ty(), ancestor->LiveFlag, "aliasret.ancestor.live"))
                    : static_cast<llvm::Value*>(builder->getInt1(true));
                auto* ancestorCleanup = builder->CreateAnd(ancestorLive,
                    builder->CreateNot(taken, "aliasret.ancestor.unselected"));
                if (ancestor->LiveFlag == nullptr)
                    ancestor->LiveFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr,
                                                       "aliasret.ancestor.owner");
                builder->CreateStore(ancestorCleanup, ancestor->LiveFlag);
            }
            found = true;
        }
        if (!found) return false;
        owner.IsOwningStruct = true;
        owner.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::ConditionalDropFlag, AllocaAtEntry(builder->getInt1Ty(), nullptr, "aliasret.local.owner"));
        builder->CreateStore(ownsSelectedTemp, owner.RarePtrs.get().ConditionalDropFlag);
        return true;
    }

std::vector<llvm::Value*> LLVMBackend::AliasOriginRootsOfArgument(const NamedVariable& arg) const
{
        std::vector<llvm::Value*> roots;
        llvm::BasicBlock* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        llvm::Function* function = here != nullptr ? here->getParent() : nullptr;
        if (function == nullptr) return roots;
        auto addRoot = [&](llvm::Value* root) {
            if (root != nullptr && std::find(roots.begin(), roots.end(), root) == roots.end())
                roots.push_back(root);
        };
        std::unordered_set<const llvm::Value*> visited;
        std::function<void(llvm::Value*)> resolve = [&](llvm::Value* value) {
            if (value == nullptr || !visited.insert(value).second) return;
            auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
            const llvm::Value* through = load != nullptr ? load->getPointerOperand() : nullptr;
            // A nested alias-return call or a local bound from one shares its own origins.
            for (const auto& call : aliasOriginCalls_)
                if (call.Function == function && call.Result != nullptr
                    && (call.Result == value || call.Result == through))
                {
                    for (const auto& root : call.Roots) addRoot(root);
                    return;
                }
            for (const auto& binding : aliasOriginBindings_)
                if (binding.Function == function && binding.Storage != nullptr
                    && (binding.Storage == value || binding.Storage == through))
                {
                    for (const auto& root : binding.Roots) addRoot(root);
                    return;
                }
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            {
                for (llvm::Value* incoming : phi->incoming_values()) resolve(incoming);
                return;
            }
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            {
                resolve(select->getTrueValue());
                resolve(select->getFalseValue());
                return;
            }
            if (load != nullptr)
            {
                resolve(load->getPointerOperand());
                return;
            }
            if (!value->getType()->isPointerTy()) return;
            const llvm::Value* base = llvm::getUnderlyingObject(value);
            if (llvm::isa<llvm::AllocaInst>(base) || llvm::isa<llvm::Argument>(base)) addRoot(value);
        };
        if (arg.Storage != nullptr) resolve(arg.Storage);
        else resolve(arg.Primary);
        return roots;
}

void LLVMBackend::RegisterAliasOriginCall(llvm::Value* result, const std::vector<llvm::Value*>& roots,
                                          const std::string& callee)
{
        if (result == nullptr || roots.empty() || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return;
        AliasOriginCall call;
        call.Result = result;
        call.Function = builder->GetInsertBlock()->getParent();
        for (auto* root : roots) call.Roots.emplace_back(root);
        call.Callee = callee;
        aliasOriginCalls_.push_back(std::move(call));
}

void LLVMBackend::BindAliasOriginLocal(const NamedVariable& nv, const std::string& name,
                                       const NamedVariable& source)
{
        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(nv.Storage);
        if (slot == nullptr || builder == nullptr || builder->GetInsertBlock() == nullptr) return;
        llvm::Function* function = builder->GetInsertBlock()->getParent();
        // Only an initializer that IS a recorded alias-return call or a bound local qualifies.
        std::string callee;
        bool matched = false;
        auto* sourceLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(source.Primary);
        const llvm::Value* through = sourceLoad != nullptr ? sourceLoad->getPointerOperand() : nullptr;
        for (const auto& call : aliasOriginCalls_)
            if (call.Function == function && call.Result != nullptr
                && (call.Result == source.Primary || call.Result == source.Storage || call.Result == through))
            {
                callee = call.Callee;
                matched = true;
            }
        for (const auto& binding : aliasOriginBindings_)
            if (binding.Function == function && binding.Storage != nullptr
                && (binding.Storage == source.Storage || binding.Storage == through))
            {
                callee = binding.Callee;
                matched = true;
            }
        if (!matched) return;
        NamedVariable probe = source;
        std::vector<llvm::Value*> roots = AliasOriginRootsOfArgument(probe);
        if (roots.empty() && source.Storage != nullptr && source.Primary != nullptr)
        {
            probe.Storage = nullptr;
            roots = AliasOriginRootsOfArgument(probe);
        }
        if (roots.empty()) return;
        AliasOriginBinding binding;
        binding.Storage = slot;
        binding.Function = function;
        binding.Name = name;
        binding.Key = std::format("aliasret#{}", ++aliasOriginKeyCounter_);
        binding.Callee = callee;
        for (auto* root : roots) binding.Roots.emplace_back(root);
        binding.RootSize = module->getDataLayout().getTypeAllocSize(slot->getAllocatedType());
        RecordMoveGenBind(binding.Key);
        aliasOriginBindings_.push_back(std::move(binding));
        aliasOriginFunctions_.insert(function);
}

bool LLVMBackend::AliasOriginActiveHere() const
{
        if (aliasOriginFunctions_.empty() || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return false;
        return aliasOriginFunctions_.count(builder->GetInsertBlock()->getParent()) != 0;
}

bool LLVMBackend::AliasOriginStoreFrees(const TypeAndValue& tv)
{
        const std::string typeName = ResolveTypeAlias(tv.TypeName);
        return tv.IsUnique
            || (!tv.Pointer && !tv.IsFunctionPointer && !typeName.empty()
                && (typeName == "string" || IsOwningValueType(typeName)));
}

static std::string AliasOriginByteRange(int64_t lo, int64_t hi) { return std::format("@{}:{}", lo, hi); }

/*
 * The object `address` points into (the first base that is not a GEP) and the bytes [lo, hi) of
 * it that `size` bytes at `address` may cover. A variable index widens the range to the whole
 * array it indexes (`a.arr[i].u` -> all of `a.arr`); a variable first index to any byte.
 */
static const llvm::Value* AliasOriginAddressBase(const llvm::Value* address, int64_t size,
                                                 const llvm::DataLayout& dl, int64_t& lo, int64_t& hi)
{
        constexpr int64_t kAny = std::numeric_limits<int64_t>::max() / 4;
        lo = 0;
        hi = size;
        bool any = false;
        const llvm::Value* value = address;
        for (int depth = 0; value != nullptr && depth < 16; ++depth)
        {
            int64_t offset = 0;
            const llvm::Value* base = llvm::GetPointerBaseWithConstantOffset(value, offset, dl);
            if (!any)
            {
                lo += offset;
                hi += offset;
            }
            const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base);
            if (gep == nullptr) return base;
            int64_t prefix = 0;
            llvm::Type* outer = nullptr;
            unsigned index = 0;
            bool widened = false;
            for (auto step = llvm::gep_type_begin(gep); step != llvm::gep_type_end(gep); ++step, ++index)
            {
                const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(step.getOperand());
                if (constant == nullptr)
                {
                    if (index == 0 || outer == nullptr || !outer->isSized()) any = true;
                    else if (!any)
                    {
                        lo = prefix;
                        hi = prefix + static_cast<int64_t>(dl.getTypeAllocSize(outer));
                    }
                    widened = true;
                    break;
                }
                if (llvm::StructType* st = step.getStructTypeOrNull())
                    prefix += static_cast<int64_t>(
                        dl.getStructLayout(st)->getElementOffset(static_cast<unsigned>(constant->getZExtValue())));
                else if (step.getIndexedType()->isSized())
                    prefix += constant->getSExtValue() * static_cast<int64_t>(dl.getTypeAllocSize(step.getIndexedType()));
                else
                    return nullptr;
                outer = step.getIndexedType();
            }
            if (!widened) return nullptr;
            if (any)
            {
                lo = -kAny;
                hi = kAny;
            }
            value = gep->getPointerOperand();
        }
        return nullptr;
}

/*
 * The index of the parameter the function returns when its whole body is `return <param>;`. A body
 * already emitted is read as IR: one entry block holding the parameter's slot, its reload and the
 * return. A callee not yet emitted (declared, body later in the file) takes the parse-tree answer.
 */
static int AliasOriginIdentityParamIR(const llvm::Function* function)
{
        if (function->size() != 1 || !function->getReturnType()->isPointerTy())
            return -1;
        const llvm::StoreInst* param = nullptr;
        const llvm::LoadInst* reload = nullptr;
        bool returned = false;
        for (const llvm::Instruction& inst : function->getEntryBlock())
        {
            if (llvm::isa<llvm::AllocaInst>(inst)) continue;
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst); store != nullptr && param == nullptr
                && llvm::isa<llvm::Argument>(store->getValueOperand()) && llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))
            {
                param = store;
                continue;
            }
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst); load != nullptr && param != nullptr && reload == nullptr
                && load->getPointerOperand() == param->getPointerOperand())
            {
                reload = load;
                continue;
            }
            if (auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&inst); ret != nullptr && reload != nullptr
                && ret->getReturnValue() == reload)
            {
                returned = true;
                continue;
            }
            return -1;
        }
        if (!returned) return -1;
        for (const llvm::Argument& arg : function->args())
            if (&arg == param->getValueOperand()) return static_cast<int>(arg.getArgNo());
        return -1;
}

static int AliasOriginIdentityParam(const llvm::Function* function,
                                    const std::unordered_map<const llvm::Function*, int>& declared)
{
        if (function == nullptr) return -1;
        // An emitted body is read as IR first; a declaration, or a defaulted wrapper (`call f(p, 3)`),
        // takes the parse-tree answer ForwardRefScanner recorded.
        if (!function->isDeclaration())
            if (const int index = AliasOriginIdentityParamIR(function); index >= 0) return index;
        auto found = declared.find(function);
        return found != declared.end() ? found->second : -1;
}

/*
 * One reaching value of a pointer local for a read. `arm` marks a value out of a `?:` join (a PHI):
 * the join is a union of its arms, and an arm on another object is skipped rather than unknown.
 * `??` lowers through a temp slot, not a PHI: the stores reaching its slot are its arms (the left
 * value and the fallback), marked the same way, so the two spellings agree.
 */
struct AliasReachingValue
{
        llvm::Value* value = nullptr;
        bool arm = false;
        // Came through a reload of another pointer local (a copy): its back-edge status is not checked.
        bool copied = false;
};

/*
 * Expands one reaching value into `out`: a join (PHI) into its arms, a reload of another pointer
 * local into that local's reaching values before the reload, and a call to a visibly identity
 * helper into its pointer argument. Everything else is a leaf. False when the expansion is unknown.
 * A reload of a `??` result (its temp slot) expands the slot's stores as join arms.
 */
static bool AliasOriginExpandReaching(llvm::Value* value, bool arm, std::vector<AliasReachingValue>& out,
                                      std::set<std::pair<const llvm::Value*, bool>>& seen,
                                      const std::unordered_map<const llvm::Function*, int>& identities,
                                      const LLVMBackend& compiler)
{
        constexpr size_t kMaxReaching = 64;
        if (!seen.insert({ value, arm }).second) return true;
        if (out.size() >= kMaxReaching) return false;
        if (auto* join = llvm::dyn_cast<llvm::PHINode>(value); join != nullptr)
        {
            for (llvm::Value* incoming : join->incoming_values())
                if (!AliasOriginExpandReaching(incoming, true, out, seen, identities, compiler)) return false;
            return true;
        }
        if (auto* reload = llvm::dyn_cast<llvm::LoadInst>(value); reload != nullptr
            && llvm::isa<llvm::AllocaInst>(reload->getPointerOperand()))
        {
            std::vector<llvm::Value*> copied;
            auto* source = llvm::cast<llvm::AllocaInst>(reload->getPointerOperand());
            if (!MainListener::ReachingPointerSlotStores(source, reload->getParent(), reload, copied) || copied.empty())
                return false;
            // The stores into a `??` result slot are its join arms (the left value and the fallback).
            const bool coalesce = compiler.FindNullCoalesceJoin(reload) != nullptr;
            const size_t first = out.size();
            for (llvm::Value* reaching : copied)
                if (!AliasOriginExpandReaching(reaching, arm || coalesce, out, seen, identities, compiler))
                    return false;
            for (size_t i = first; i < out.size(); ++i) out[i].copied = true;
            return true;
        }
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(value); call != nullptr)
        {
            const int index = AliasOriginIdentityParam(call->getCalledFunction(), identities);
            if (index >= 0 && index < static_cast<int>(call->arg_size()))
                return AliasOriginExpandReaching(call->getArgOperand(index), arm, out, seen, identities, compiler);
        }
        out.push_back({ value, arm });
        return true;
}

bool LLVMBackend::AliasOriginPointerTarget(const llvm::Value* pointerSlot, const llvm::Value* slot,
                                           uint64_t slotSize, std::vector<std::pair<int64_t, int64_t>>& spans,
                                           bool* widened, std::vector<const llvm::Value*>* places,
                                           llvm::BasicBlock* atBlock, llvm::Instruction* before) const
{
        auto* local = llvm::dyn_cast_or_null<llvm::AllocaInst>(const_cast<llvm::Value*>(pointerSlot));
        if (local == nullptr || local == slot || module == nullptr || atBlock == nullptr
            || !local->getAllocatedType()->isPointerTy())
            return false;
        std::vector<llvm::Value*> reaching;
        std::vector<llvm::Value*> backEdgeOnly;
        if (!MainListener::ReachingPointerSlotStores(local, atBlock, before, reaching, nullptr,
                slot == nullptr ? &backEdgeOnly : nullptr) || reaching.empty())
            return false;
        bool usingBackEdgePlaces = false;
        if (slot == nullptr && !backEdgeOnly.empty())
        {
            const bool plainPlaces = std::all_of(backEdgeOnly.begin(), backEdgeOnly.end(), [](llvm::Value* value) {
                if (llvm::isa<llvm::AllocaInst>(value) || llvm::isa<llvm::ConstantPointerNull>(value)) return true;
                const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
                return gep != nullptr && gep->hasAllConstantIndices();
            });
            if (plainPlaces)
            {
                // A back-edge rebind is a store target; the first-pass value stays unknown as in ALIASRET7.
                reaching = backEdgeOnly;
                usingBackEdgePlaces = true;
            }
        }
        // Expand each selected reaching value through joins, copies and identity helpers.
        std::vector<AliasReachingValue> values;
        std::set<std::pair<const llvm::Value*, bool>> seen;
        for (llvm::Value* value : reaching)
            if (!AliasOriginExpandReaching(value, false, values, seen, aliasIdentityParams, *this)) return false;
        // Acyclic plain places and back-edge-only store targets may name several places; other loop sets stay unknown.
        // Copies also stay unknown because their reaching stores are not the pointer slot's direct definitions.
        bool multiPlain = false;
        {
            size_t plainValues = 0;
            bool copiedPlain = false;
            for (const AliasReachingValue& item : values)
            {
                if (item.arm || llvm::isa<llvm::ConstantPointerNull>(item.value)) continue;
                ++plainValues;
                copiedPlain = copiedPlain || item.copied;
            }
            if (plainValues >= 2 && !copiedPlain)
            {
                if (usingBackEdgePlaces) multiPlain = true;
                else
                {
                    std::vector<llvm::Value*> again;
                    bool crosses = false;
                    multiPlain = MainListener::ReachingPointerSlotStores(local, atBlock, before, again, &crosses)
                        && !crosses;
                }
            }
        }
        constexpr int64_t kAny = std::numeric_limits<int64_t>::max() / 4;
        const llvm::DataLayout& dl = module->getDataLayout();
        bool plain = false;
        const llvm::Value* plainPlace = nullptr;
        spans.clear();
        if (places != nullptr) places->clear();
        if (widened != nullptr) *widened = false;
        for (const AliasReachingValue& item : values)
        {
            const llvm::Value* value = item.value;
            // A null reaching value (an arm or a provably null `??` left side) holds no origin bytes.
            if (llvm::isa<llvm::ConstantPointerNull>(value)) continue;
            int64_t offset = 0;
            int64_t bytes = slot != nullptr ? static_cast<int64_t>(slotSize) : kAny;
            const llvm::Value* base = nullptr;
            const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
            if (slot != nullptr && gep != nullptr && !gep->hasAllConstantIndices())
            {
                // A run-time index stands for the whole array it indexes, as for the kills.
                int64_t lo = 0, hi = 0;
                base = AliasOriginAddressBase(value, 0, dl, lo, hi);
                if (lo != -kAny) { offset = lo; bytes = hi - lo; }
                else offset = 0;
                if (widened != nullptr) *widened = true;
            }
            else
            {
                base = llvm::GetPointerBaseWithConstantOffset(value, offset, dl);
                if (slot != nullptr) bytes = static_cast<int64_t>(slotSize) - offset;
                if (gep != nullptr && gep->getResultElementType()->isSized())
                    bytes = std::min(bytes, static_cast<int64_t>(dl.getTypeAllocSize(gep->getResultElementType())));
                else if (const auto* whole = llvm::dyn_cast<llvm::AllocaInst>(value); whole != nullptr && whole == base)
                    bytes = std::min(bytes, static_cast<int64_t>(dl.getTypeAllocSize(whole->getAllocatedType())));
            }
            if (slot == nullptr)
            {
                // A store: each local or parameter this may point into is a place; an arm on another object is skipped.
                if (!llvm::isa<llvm::AllocaInst>(base) && !llvm::isa<llvm::Argument>(base))
                {
                    if (item.arm) continue;
                    return false;
                }
                if (offset < 0) return false;
                // Direct (non-join) values must name one place: a loop that re-points the pointer is
                // flow-insensitive here, so several direct places stay unknown (no kill, as before).
                if (!item.arm && !multiPlain && plainPlace != nullptr && base != plainPlace) return false;
                if (!item.arm) plainPlace = base;
                spans.emplace_back(offset, bytes);
                if (places != nullptr) places->push_back(base);
                continue;
            }
            // An arm on another object (a local other than the origin, a global, a load of a global pointer)
            // is not the origin. A parameter or call-result arm stays unknown: the read is not resolved.
            const auto* loaded = llvm::dyn_cast<llvm::LoadInst>(base);
            const bool otherObject = llvm::isa<llvm::AllocaInst>(base) || llvm::isa<llvm::GlobalVariable>(base)
                || (loaded != nullptr && llvm::isa<llvm::GlobalVariable>(loaded->getPointerOperand()));
            if ((item.arm || multiPlain) && otherObject && base != slot) continue;
            if (base != slot || offset < 0 || offset >= static_cast<int64_t>(slotSize)) return false;
            spans.emplace_back(offset, bytes);
            plain = plain || !item.arm;
        }
        if (spans.empty()) return false;
        if (slot == nullptr) return true;
        // A mix of plain places (`k ? &x.inner : &o.inner` through a loop) at different offsets is unknown;
        // join arms on the origin may differ and read their union. Acyclic plain places read like arms.
        if (plain && !multiPlain)
            for (const auto& span : spans)
                if (span.first != spans.front().first) return false;
        return true;
}

/*
 * The bytes of the alias local `slot` a read takes, as an "@lo:hi" field (movedf::IsPathMoved
 * matches it against the kills by overlap). A read through a dereference (`x.inner.u->v`) takes
 * the pointer it loads out of the local; a read through or of a pointer local whose every reaching
 * value is `&x` + offset takes those bytes of x. Anything not provably inside the local is the
 * whole slot (`resolved` false).
 */
std::string LLVMBackend::AliasOriginReadRange(const NamedVariable& receiver, const llvm::Value* slot,
                                              uint64_t slotSize, bool* resolved, bool* direct,
                                              AliasOriginVia* via) const
{
        if (resolved != nullptr) *resolved = false;
        if (direct != nullptr) *direct = true;
        const std::string whole = AliasOriginByteRange(0, static_cast<int64_t>(slotSize));
        if (module == nullptr || slotSize == 0) return whole;
        const llvm::DataLayout& dl = module->getDataLayout();
        const llvm::Value* value = receiver.Storage != nullptr ? receiver.Storage : receiver.Primary;
        int64_t loadedSize = -1;
        auto inSlot = [&](int64_t lo, int64_t hi) {
            if (lo < 0 || hi <= lo || hi > static_cast<int64_t>(slotSize)) return whole;
            if (resolved != nullptr) *resolved = true;
            return AliasOriginByteRange(lo, hi);
        };
        for (int depth = 0; value != nullptr && depth < 16; ++depth)
        {
            if (!value->getType()->isPointerTy())
            {
                // A loaded value (no address): the bytes it was loaded from.
                const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                if (load == nullptr || !load->getType()->isSized()) return whole;
                loadedSize = static_cast<int64_t>(dl.getTypeStoreSize(load->getType()));
                value = load->getPointerOperand();
                continue;
            }
            int64_t size = loadedSize;
            if (size < 0)
                if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
                    gep != nullptr && gep->getResultElementType()->isSized())
                    size = static_cast<int64_t>(dl.getTypeAllocSize(gep->getResultElementType()));
            int64_t lo = 0, hi = 0;
            const llvm::Value* base = AliasOriginAddressBase(value, std::max<int64_t>(size, 0), dl, lo, hi);
            auto pointerLocal = [&](const llvm::Value* v) {
                const auto* local = llvm::dyn_cast_or_null<llvm::AllocaInst>(v);
                return local != nullptr && local != slot && local->getAllocatedType()->isPointerTy();
            };
            // The pointer local itself, read whole (`use(ip)`): all of the place it holds.
            if (via != nullptr && base == value && pointerLocal(base))
            {
                if (direct != nullptr) *direct = false;
                *via = AliasOriginVia{ base, nullptr, true, 0, 0 };
                return {};
            }
            // An address inside what a pointer local holds (`ip->u`, `*np`): those bytes of that place.
            if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(base);
                via != nullptr && load != nullptr && pointerLocal(load->getPointerOperand()))
            {
                *via = AliasOriginVia{ load->getPointerOperand(), load, base == value || size <= 0, lo, hi };
                return {};
            }
            if (base == nullptr) return whole;
            if (base == slot)
            {
                if (size <= 0) return whole;
                return inSlot(lo, hi);
            }
            // The address is inside a pointee: step to the pointer loaded to reach it.
            const llvm::Value* loaded = base;
            if (const auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(loaded))
                loaded = extract->getAggregateOperand();
            const auto* load = llvm::dyn_cast<llvm::LoadInst>(loaded);
            if (load == nullptr || !load->getType()->isSized()) return whole;
            if (direct != nullptr) *direct = false;
            loadedSize = static_cast<int64_t>(dl.getTypeStoreSize(load->getType()));
            value = load->getPointerOperand();
        }
        return whole;
}

void LLVMBackend::NoteAliasOriginStore(llvm::Value* destination, bool frees,
                                       const std::function<std::string()>& display)
{
        if (destination == nullptr || !AliasOriginActiveHere()) return;
        llvm::Function* function = builder->GetInsertBlock()->getParent();
        // A whole store into the bound local itself gives it a fresh value on this path.
        for (const auto& binding : aliasOriginBindings_)
            if (binding.Function == function && binding.Storage == destination)
                RecordMoveGenBind(binding.Key);
        if (!frees) return;
        llvm::Type* destType = nullptr;
        if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(destination))
            destType = gep->getResultElementType();
        else if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(destination))
            destType = alloca->getAllocatedType();
        const llvm::DataLayout& dl = module->getDataLayout();
        // A store at a run-time index (`a.arr[i].u = ...`) may free any element of that array.
        int64_t destOffset = 0, destEnd = 0;
        const llvm::Value* destBase = nullptr;
        if (destType != nullptr && destType->isSized())
            destBase = AliasOriginAddressBase(
                destination, static_cast<int64_t>(dl.getTypeAllocSize(destType)), dl, destOffset, destEnd);
        else if (llvm::isa<llvm::LoadInst>(destination))
            destBase = destination;   // `*ap = ...`: the whole place the pointer holds
        else
            return;
        auto boundHere = [&](const AliasOriginBinding& binding) {
            if (binding.Function != function || binding.Storage == nullptr) return false;
            const NamedVariable* bound = FindVariableByStorage(binding.Storage);
            return bound != nullptr && bound->IsAliasBorrow;
        };
        // Through a pointer local (`ap->u = ...`, `*ap = ...`): resolved once the body is complete.
        if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(destBase); load != nullptr
            && llvm::isa<llvm::AllocaInst>(load->getPointerOperand())
            && load->getPointerOperand()->getType()->isPointerTy())
        {
            const std::string shown = display ? display() : std::string();
            for (const auto& binding : aliasOriginBindings_)
            {
                if (!boundHere(binding)) continue;
                const size_t mark = moveEventLog_[function].size();
                RecordMoveKillField(binding.Key, "@via");
                if (moveEventLog_[function].size() != mark + 1) continue;
                movedf::EventVia& via = moveEventLog_[function].back().via.mut();
                via.slot = const_cast<llvm::Value*>(load->getPointerOperand());
                via.point = const_cast<llvm::LoadInst*>(load);
                via.whole = load == destination;
                via.lo = destOffset;
                via.hi = destEnd;
                via.display = shown;
                for (const auto& root : binding.Roots)
                {
                    int64_t lo = 0, hi = 0;
                    const llvm::Value* base = root != nullptr
                        ? AliasOriginAddressBase(root, 0, module->getDataLayout(), lo, hi) : nullptr;
                    via.origins.push_back(base != nullptr ? FindVariableNameByStorage(base) : std::string());
                }
                via.line = static_cast<int>(currentLine);
            }
            return;
        }
        if (!llvm::isa_and_nonnull<llvm::AllocaInst>(destBase) && !llvm::isa_and_nonnull<llvm::Argument>(destBase))
            return;
        for (const auto& binding : aliasOriginBindings_)
        {
            if (!boundHere(binding)) continue;
            const std::string range = AliasOriginKillRange(binding, destBase, destOffset, destEnd);
            if (range.empty()) continue;
            RecordMoveKillField(binding.Key, range);
            aliasOriginKills_.try_emplace(movedf::DisplayPath(binding.Key, range),
                AliasOriginKill{ binding.Name, FindVariableNameByStorage(destBase), binding.Callee,
                                 display ? display() : std::string(), static_cast<int>(currentLine) });
        }
}

std::string LLVMBackend::AliasOriginKillRange(const AliasOriginBinding& binding, const llvm::Value* destBase,
                                              int64_t destOffset, int64_t destEnd, size_t* rootIndex) const
{
        const llvm::DataLayout& dl = module->getDataLayout();
        for (size_t index = 0; index < binding.Roots.size(); ++index)
        {
            const auto& root = binding.Roots[index];
            if (root == nullptr) continue;
            if (rootIndex != nullptr) *rootIndex = index;
            const int64_t rootSize = static_cast<int64_t>(binding.RootSize);
            int64_t rootOffset = 0, rootEnd = 0;
            const llvm::Value* rootBase = AliasOriginAddressBase(root, rootSize, dl, rootOffset, rootEnd);
            if (rootBase != destBase || rootOffset >= destEnd || destOffset >= rootEnd) continue;
            // Kill only the bytes of the alias local the store freed (`a.u = ...` leaves `x.inner`);
            // a root at a run-time index (`f(a.arr[i])`) may be any element, so all of them.
            if (rootEnd - rootOffset != rootSize) return AliasOriginByteRange(0, rootSize);
            return AliasOriginByteRange(std::max(destOffset, rootOffset) - rootOffset,
                                        std::min(destEnd, rootEnd) - rootOffset);
        }
        return {};
}

/*
 * Pointer-local reads and stores of F's alias locals, recorded at codegen as "@via" events, are
 * resolved here on the finished CFG (a loop's back edge re-pointing `ip` is a reaching store). A
 * pointer whose every reaching value is one place + constant offset stands for those bytes; a
 * mixed or unknown pointer drops the event (no read, no kill).
 */
void LLVMBackend::ResolveAliasOriginVias(llvm::Function* F)
{
        auto log = moveEventLog_.find(F);
        if (log == moveEventLog_.end() || module == nullptr) return;
        for (auto& event : log->second)
        {
            if (event.via.get().slot == nullptr) continue;
            const AliasOriginBinding* binding = nullptr;
            for (const auto& candidate : aliasOriginBindings_)
                if (candidate.Function == F && candidate.Key == event.name) binding = &candidate;
            auto* point = llvm::dyn_cast_or_null<llvm::Instruction>(static_cast<llvm::Value*>(event.via.get().point));
            llvm::BasicBlock* block = point != nullptr ? point->getParent() : event.block;
            llvm::Instruction* before = point;
            if (point != nullptr && event.via.get().inclusive) before = point->getNextNode();
            else if (point == nullptr && block != nullptr) before = block->empty() ? nullptr : &block->front();
            const bool isUse = event.kind == movedf::EventKind::Use;
            std::vector<std::pair<int64_t, int64_t>> spans;
            std::vector<const llvm::Value*> places;
            bool widened = false;
            std::string range;
            if (binding != nullptr && block != nullptr
                && AliasOriginPointerTarget(event.via.get().slot, isUse ? static_cast<const llvm::Value*>(binding->Storage) : nullptr,
                                            isUse ? binding->RootSize : 0, spans, &widened, &places, block, before))
            {
                // The bytes of every reaching place, unioned (a read through a join reads each arm's bytes).
                const bool whole = event.via.get().whole || widened;
                if (isUse)
                {
                    // One range per reaching place: a read through `k ? &x.f : &x.g` never takes the gap between.
                    for (const auto& [at, bytes] : spans)
                    {
                        const int64_t from = std::max<int64_t>(at + (whole ? 0 : event.via.get().lo), 0);
                        const int64_t to = std::min<int64_t>(whole ? at + bytes : at + event.via.get().hi,
                                                             static_cast<int64_t>(binding->RootSize));
                        if (from >= to) continue;
                        if (!range.empty()) range += '|';
                        range += AliasOriginByteRange(from, to);
                    }
                }
                else
                {
                    // A store kills each reaching span's bytes, one range per span (never the hull: a gap
                    // between two arms of one origin stays readable). The event joins them with '|'.
                    std::vector<std::string> pieces;
                    for (size_t i = 0; i < spans.size() && i < places.size(); ++i)
                    {
                        const auto& [at, bytes] = spans[i];
                        size_t root = 0;
                        const std::string piece = AliasOriginKillRange(*binding, places[i],
                            at + (whole ? 0 : event.via.get().lo), whole ? at + bytes : at + event.via.get().hi, &root);
                        uint64_t pieceLo = 0, pieceHi = 0;
                        if (!movedf::ParseByteRangeField(piece, pieceLo, pieceHi)) continue;
                        if (std::find(pieces.begin(), pieces.end(), piece) != pieces.end()) continue;
                        pieces.push_back(piece);
                        // The body's scopes are gone here: the origin name was kept when the store was seen.
                        aliasOriginKills_.try_emplace(movedf::DisplayPath(binding->Key, piece),
                            AliasOriginKill{ binding->Name,
                                             root < event.via.get().origins.size() ? event.via.get().origins[root] : std::string(),
                                             binding->Callee, event.via.get().display, event.via.get().line });
                    }
                    for (const std::string& piece : pieces) range += (range.empty() ? "" : "|") + piece;
                }
            }
            event.via.mut().slot = nullptr;
            event.field = range;
            // Dropped in place (sites hold log indices): a use of a name nothing kills.
            if (range.empty())
            {
                event.kind = movedf::EventKind::Use;
                event.name = "aliasret#unresolved";
                event.reportLinear = false;
            }
        }
}

/*
 * True unless every struct the GEP chain from the alias local `slot` to `address` indexes into is
 * a known CFlat struct with no destructor of its own. A user `~T()` or a C++ class destructor may
 * free what a raw pointer field holds; an unknown or unreachable path counts as one that may.
 */
bool LLVMBackend::AliasOriginPathMayFreeRawField(const llvm::Value* address, const llvm::Value* slot)
{
        auto structMayFree = [&](llvm::StructType* st) {
            if (st->isLiteral()) return false;
            const std::string name = st->getName().str();
            auto it = dataStructures.find(name);
            if (it == dataStructures.end() || it->second.StructType != st)
            {
                it = std::find_if(dataStructures.begin(), dataStructures.end(),
                    [&](const auto& entry) { return entry.second.StructType == st; });
                if (it == dataStructures.end()) return true;
            }
            return it->second.Destructor != nullptr || IsCxxRecord(it->first)
                || GetFunction("~" + it->first) != nullptr;
        };
        const llvm::Value* value = address;
        for (int depth = 0; value != nullptr && depth < 16; ++depth)
        {
            if (value == slot) return false;
            const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value);
            if (gep == nullptr) return true;
            for (auto step = llvm::gep_type_begin(gep); step != llvm::gep_type_end(gep); ++step)
                if (llvm::StructType* st = step.getStructTypeOrNull(); st != nullptr && structMayFree(st))
                    return true;
            value = gep->getPointerOperand();
        }
        return true;
}

void LLVMBackend::NoteAliasOriginRead(const NamedVariable& receiver, bool asReceiver, llvm::Value* readValue)
{
        if (receiver.IdentifierLine <= 0 || receiver.CallerName.empty() || !AliasOriginActiveHere()) return;
        // A by-value scalar field (`x.n`), or a raw pointer field (`x.p`, slot pointer-typed) no
        // destructor on its path may delete, is the local's own copy: no owning store frees it.
        const NamedVariable* live = FindLiveNamedVariable(receiver.CallerName);
        if (live == nullptr || live->Storage == nullptr) return;
        const TypeAndValue& read = receiver.TypeAndValue;
        llvm::Function* function = builder->GetInsertBlock()->getParent();
        auto recordUse = [&](const AliasOriginBinding& binding, const std::string& range) {
            RecordMoveUse(binding.Key, range, receiver.IdentifierLine, receiver.IdentifierColumn);
            auto log = moveEventLog_.find(function);
            if (log != moveEventLog_.end() && !log->second.empty() && log->second.back().name == binding.Key)
                log->second.back().reportLinear = true;
        };
        // x's own by-value scalar bytes (`x.arr[1].n`, `ip->n`) are its copy: no owning store frees them.
        const bool scalarRead = !read.Pointer && !read.IsFunctionPointer && !read.IsArrayView
            && !AliasOriginStoreFrees(read);
        if (!live->IsAliasBorrow)
        {
            // A pointer local holding `&x` + offset (`I2* ip = &x.inner;`): reads through it read x.
            // `ip->n` / `ip->get()`: the dereference read that follows names the bytes it takes.
            auto* pointerSlot = llvm::dyn_cast<llvm::AllocaInst>(live->Storage);
            if (pointerSlot == nullptr || !pointerSlot->getAllocatedType()->isPointerTy()
                || (asReceiver && receiver.Storage == pointerSlot))
                return;
            for (const auto& binding : aliasOriginBindings_)
            {
                if (binding.Function != function || binding.Storage == nullptr) continue;
                const NamedVariable* bound = FindVariableByStorage(binding.Storage);
                if (bound == nullptr || !bound->IsAliasBorrow) continue;
                bool resolved = false, direct = false;
                AliasOriginVia via;
                AliasOriginReadRange(receiver, binding.Storage, binding.RootSize, &resolved, &direct, &via);
                if (via.Slot == nullptr || (direct && scalarRead)) continue;
                const size_t mark = moveEventLog_[function].size();
                recordUse(binding, "@via");
                if (moveEventLog_[function].size() != mark + 1) continue;
                movedf::Event& event = moveEventLog_[function].back();
                auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(readValue);
                event.via.mut().slot = const_cast<llvm::Value*>(via.Slot);
                event.via.mut().whole = via.Whole;
                event.via.mut().lo = via.Lo;
                event.via.mut().hi = via.Hi;
                // Where the pointer is read: its load, else just after the last instruction emitted.
                if (via.Point != nullptr) event.via.mut().point = const_cast<llvm::Instruction*>(via.Point);
                else if (load != nullptr && load->getPointerOperand() == via.Slot) event.via.mut().point = load;
                else
                {
                    event.via.mut().point = const_cast<llvm::Instruction*>(event.anchor);
                    event.via.mut().inclusive = true;
                }
                if (receiver.Storage == pointerSlot && load != nullptr && load->getPointerOperand() == pointerSlot)
                    event.via.mut().pointerRead = load;
            }
            return;
        }
        const auto* loadedRead = llvm::dyn_cast_or_null<llvm::LoadInst>(receiver.Primary);
        const llvm::Value* fieldAddress = receiver.Storage != nullptr ? receiver.Storage
            : loadedRead != nullptr ? loadedRead->getPointerOperand() : nullptr;
        const auto* fieldGep = llvm::dyn_cast_or_null<llvm::GEPOperator>(fieldAddress);
        const bool rawPointerField = read.Pointer && !read.IsUnique && fieldGep != nullptr
            && fieldGep->getResultElementType()->isPointerTy()
            && !AliasOriginPathMayFreeRawField(fieldAddress, live->Storage);
        if (!FieldMoveKey(receiver).empty() && !receiver.FieldPathHasPointerDereference
            && !receiver.IsElementAccess && !read.IsFunctionPointer && !read.IsArrayView
            && (read.Pointer ? rawPointerField : !AliasOriginStoreFrees(read)))
            return;
        for (const auto& binding : aliasOriginBindings_)
            if (binding.Function == function && binding.Storage == live->Storage)
            {
                bool resolved = false, direct = false;
                const std::string range = AliasOriginReadRange(receiver, binding.Storage, binding.RootSize,
                                                               &resolved, &direct);
                if (!(resolved && direct && scalarRead)) recordUse(binding, range);
            }
}

std::string LLVMBackend::AliasOriginDivergenceMessage(const std::string& key) const
{
        auto it = aliasOriginKills_.find(key);
        // A read range ("<key>.@lo:hi", or "@lo:hi|@lo:hi" for the arms of a join) names the earliest
        // kill whose freed range overlaps one of its parts.
        const size_t dot = key.rfind(".@");
        if (it == aliasOriginKills_.end() && dot != std::string::npos)
        {
            const std::string prefix = key.substr(0, dot + 1);
            for (size_t start = dot + 1; start <= key.size();)
            {
                const size_t bar = key.find('|', start);
                uint64_t lo = 0, hi = 0;
                if (movedf::ParseByteRangeField(key.substr(start, bar == std::string::npos ? std::string::npos : bar - start), lo, hi))
                    for (auto k = aliasOriginKills_.lower_bound(prefix);
                         k != aliasOriginKills_.end() && k->first.starts_with(prefix); ++k)
                    {
                        uint64_t klo = 0, khi = 0;
                        if (movedf::ParseByteRangeField(k->first.substr(prefix.size()), klo, khi)
                            && klo < hi && lo < khi && (it == aliasOriginKills_.end() || k->second.Line < it->second.Line))
                            it = k;
                    }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
        }
        if (it == aliasOriginKills_.end()) return {};
        const AliasOriginKill& kill = it->second;
        const std::string origin = kill.Origin.empty() ? std::string("its argument") : "'" + kill.Origin + "'";
        const std::string callee = kill.Callee.empty() ? std::string("its initializer")
                                                       : "'" + kill.Callee + "'";
        return std::format(
            "cannot read '{}' after '{}' was reassigned at line {}: '{}' shares what {} owns through "
            "the alias return of {}, and that reassignment freed it; finish using '{}' before "
            "reassigning '{}'", kill.Binding, kill.Store, kill.Line, kill.Binding, origin, callee,
            kill.Binding, kill.Store);
}

void LLVMBackend::UnregisterOwnedStructTemp(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(pendingOwnedStructTemps,
            [&](const PendingOwnedStructTemp& e) { return e.Alloca == value; });
    }

void LLVMBackend::ReleaseOwnedStructTempInPlace(llvm::Value* value)
{
        if (value == nullptr) return;
        for (auto& e : pendingOwnedStructTemps)
            if (e.Alloca == value) e.Alloca = nullptr;
    }

size_t LLVMBackend::MarkAliasDeclTemps() const
{
        return aliasDeclTemps_.size();
    }

void LLVMBackend::DeferAliasDeclStructTemp(llvm::Value* alloca)
{
        if (alloca != nullptr) aliasDeclTemps_.push_back({ alloca });
    }

bool LLVMBackend::ExtendOwnedStructTempToScope(const PendingOwnedStructTemp& temp)
{
        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(temp.Alloca);
        if (slot == nullptr || temp.ArrayCount != 0 || temp.Block == nullptr || !IsInsertBlockLive())
            return false;
        // An unflagged temp runs its destructor unconditionally at scope end: it must have been
        // built on every path to here, which is what its block dominating this point proves.
        if (temp.LiveFlag == nullptr)
        {
            std::optional<llvm::DominatorTree> domTree;
            if (!OwnedTempDominatesHere(temp.Block, builder->GetInsertBlock(), domTree)) return false;
        }
        // `alias C r = p?.c`: r names an object that can change, no longer the fresh default one.
        for (llvm::User* user : slot->users())
            if (IsNullConditionalPlace(user))
                llvm::cast<llvm::PHINode>(user)->setMetadata("cflat.cxx.nc.place", nullptr);
        const std::string name = "$alias" + std::to_string(nextDeclSequence);
        NamedVariable& owner = GetOrCreateStackVariable(name);
        owner.Storage = slot;
        owner.BaseType = slot->getAllocatedType();
        owner.TypeAndValue.TypeName = temp.TypeName;
        owner.TypeAndValue.VariableName = name;
        owner.IsOwningStruct = true;
        owner.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::ConditionalDropFlag, temp.LiveFlag);
        owner.DeclarationBlock = builder->GetInsertBlock();
        owner.DeclarationScopeDepth = stackNamedVariable.size();
        return true;
    }

void LLVMBackend::SettleAliasDeclTemps(size_t mark, bool bound)
{
        // Unbound: the temps stay on the ledger for the statement-end free. Bound: each leaves the
        // ledger; one that cannot extend to the scope leaks, never a use after free.
        for (size_t i = mark; bound && i < aliasDeclTemps_.size(); ++i)
        {
            const AliasDeclTemp& t = aliasDeclTemps_[i];
            auto it = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [&](const PendingOwnedStructTemp& e) { return e.Alloca == t.Alloca; });
            if (it != pendingOwnedStructTemps.end())
            {
                ExtendOwnedStructTempToScope(*it);
                std::erase_if(pendingOwnedStructTemps,
                    [&](const PendingOwnedStructTemp& e) { return e.Alloca == t.Alloca; });
                continue;
            }
            // A conditional reference binding points at the selected arm through a pointer PHI.
            auto slots = FindPendingStructTempOwnersOf(t.Alloca);
            std::vector<PendingOwnedStructTemp> selected;
            std::string typeName;
            bool completeJoin = !slots.empty() && t.Alloca->getType()->isPointerTy();
            for (llvm::Value* slot : slots)
            {
                auto source = std::find_if(pendingOwnedStructTemps.begin(),
                    pendingOwnedStructTemps.end(), [&](const PendingOwnedStructTemp& e) {
                        return e.Alloca == slot && e.ArrayCount == 0
                            && IsCxxRecord(e.TypeName);
                    });
                if (source == pendingOwnedStructTemps.end())
                {
                    completeJoin = false;
                    break;
                }
                if (typeName.empty()) typeName = source->TypeName;
                else if (ResolveTypeAlias(typeName) != ResolveTypeAlias(source->TypeName))
                {
                    completeJoin = false;
                    break;
                }
                selected.push_back(*source);
            }
            std::unordered_set<const llvm::Value*> selectedSlots;
            for (const auto& source : selected) selectedSlots.insert(source.Alloca);
            std::unordered_set<const llvm::Value*> leaves;
            std::unordered_map<const llvm::Value*, int> states;
            std::function<bool(const llvm::Value*)> collectLeaves = [&](const llvm::Value* value) {
                if (selectedSlots.contains(value))
                {
                    leaves.insert(value);
                    return true;
                }
                if (value == nullptr) return false;
                auto state = states.find(value);
                if (state != states.end()) return state->second == 1 || state->second == 2;
                states.emplace(value, 1);
                bool valid = false;
                if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                {
                    valid = phi->getNumIncomingValues() != 0;
                    for (const llvm::Value* incoming : phi->incoming_values())
                        valid = collectLeaves(incoming) && valid;
                }
                else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                    valid = collectLeaves(select->getTrueValue())
                        && collectLeaves(select->getFalseValue());
                else if (const auto* op = llvm::dyn_cast<llvm::Operator>(value);
                    op != nullptr && (op->getOpcode() == llvm::Instruction::BitCast
                        || op->getOpcode() == llvm::Instruction::AddrSpaceCast))
                    valid = collectLeaves(op->getOperand(0));
                else if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                    valid = collectLeaves(gep->getPointerOperand());
                states[value] = valid ? 2 : 3;
                return valid;
            };
            completeJoin = completeJoin && collectLeaves(t.Alloca) && leaves == selectedSlots;
            llvm::Type* objectType = completeJoin
                ? GetType(TypeAndValue{ .TypeName = typeName }) : nullptr;
            if (!completeJoin || objectType == nullptr) continue;
            // The owner names the whole object the join selects, never the bound interior pointer.
            llvm::Value* root = JoinCompleteObjectRoot(t.Alloca, selectedSlots);
            if (root == nullptr) continue;
            const std::string name = "$alias" + std::to_string(nextDeclSequence++);
            NamedVariable& owner = GetOrCreateStackVariable(name);
            owner.Storage = root;
            owner.BaseType = objectType;
            owner.TypeAndValue.TypeName = typeName;
            owner.TypeAndValue.VariableName = name;
            owner.IsOwningStruct = true;
            if (std::any_of(selected.begin(), selected.end(), [](const auto& source) {
                    return source.LiveFlag != nullptr;
                }))
            {
                owner.RarePtrs.mut().ConditionalDropFlag = AllocaAtEntry(
                    builder->getInt1Ty(), nullptr, "alias.join.live");
                llvm::Value* selectedLive = builder->getInt1(false);
                for (const auto& source : selected)
                {
                    llvm::Value* sourceLive = source.LiveFlag != nullptr
                        ? static_cast<llvm::Value*>(builder->CreateLoad(
                            builder->getInt1Ty(), source.LiveFlag, "alias.arm.live"))
                        : static_cast<llvm::Value*>(builder->getInt1(true));
                    auto* isSelected = builder->CreateICmpEQ(root, source.Alloca,
                        "alias.arm.selected");
                    selectedLive = builder->CreateSelect(isSelected, sourceLive, selectedLive,
                        "alias.join.selected.live");
                }
                builder->CreateStore(selectedLive, owner.RarePtrs.get().ConditionalDropFlag);
            }
            owner.DeclarationBlock = builder->GetInsertBlock();
            owner.DeclarationScopeDepth = stackNamedVariable.size();
            std::erase_if(pendingOwnedStructTemps, [&](const PendingOwnedStructTemp& e) {
                return std::any_of(selected.begin(), selected.end(), [&](const auto& source) {
                    return source.Alloca == e.Alloca;
                });
            });
        }
        aliasDeclTemps_.resize(std::min(mark, aliasDeclTemps_.size()));
    }

llvm::Value* LLVMBackend::JoinCompleteObjectRoot(llvm::Value* value,
    const std::unordered_set<const llvm::Value*>& selectedSlots)
{
        // Mirrors the leaf walk of the join (validated by the caller): a join PHI or select is rebuilt
        // over each arm's complete object, so an interior member/base pointer maps to its object.
        std::unordered_map<const llvm::Value*, llvm::Value*> roots;
        std::function<llvm::Value*(llvm::Value*)> rootOf = [&](llvm::Value* current) -> llvm::Value* {
            if (selectedSlots.contains(current)) return current;
            if (auto memo = roots.find(current); memo != roots.end()) return memo->second;
            if (auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                auto* rootPhi = llvm::PHINode::Create(phi->getType(), phi->getNumIncomingValues(),
                    "cxx_object_join", phi);
                roots.emplace(current, rootPhi);
                for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                    rootPhi->addIncoming(rootOf(phi->getIncomingValue(i)), phi->getIncomingBlock(i));
                return rootPhi;
            }
            llvm::Value* root = nullptr;
            if (auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
                root = builder->CreateSelect(select->getCondition(), rootOf(select->getTrueValue()),
                    rootOf(select->getFalseValue()), "cxx_object_select");
            else if (auto* op = llvm::dyn_cast<llvm::Operator>(current);
                op != nullptr && (op->getOpcode() == llvm::Instruction::BitCast
                    || op->getOpcode() == llvm::Instruction::AddrSpaceCast))
                root = rootOf(op->getOperand(0));
            else if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(current))
                root = rootOf(gep->getPointerOperand());
            roots.emplace(current, root);
            return root;
        };
        return rootOf(value);
    }

void LLVMBackend::RequeueLocalAboveSettledTemps(llvm::Value* slot, uint64_t firstSeq)
{
        // The local was registered before its initializer ran, so its sequence is older than the
        // owners settled since firstSeq. Scope exit drops newest first: take a newer sequence so
        // the local (and its by-value members) die before the temps it extends, as clang does.
        if (slot == nullptr || stackNamedVariable.empty()) return;
        for (auto& entry : stackNamedVariable.back().namedVariable)
        {
            NamedVariable& local = entry.second;
            if (local.Storage != slot || local.DeclSequence == 0 || local.DeclSequence >= firstSeq)
                continue;
            local.DeclSequence = nextDeclSequence++;
            return;
        }
    }

void LLVMBackend::DiscardAliasDeclTemps(size_t mark)
{
        // A temp not settled by its declarator is taken off the ledger: it may be the bound one,
        // and a leak is safe where a statement-end free would be a use after free.
        for (size_t i = mark; i < aliasDeclTemps_.size(); ++i)
            std::erase_if(pendingOwnedStructTemps, [&](const PendingOwnedStructTemp& e) {
                return e.Alloca == aliasDeclTemps_[i].Alloca; });
        if (mark < aliasDeclTemps_.size())
            aliasDeclTemps_.erase(aliasDeclTemps_.begin() + static_cast<long>(mark), aliasDeclTemps_.end());
    }

void LLVMBackend::FlushOwnedStructTemps()
{
        if (pendingOwnedStructTemps.empty()) return;

        auto temps = std::move(pendingOwnedStructTemps);
        pendingOwnedStructTemps.clear();
        ReverseFullExprTemps(temps, 0);
        // ONE pass in ledger order. A guarded free opens blocks, so the insert block is re-read
        // per temp and the dominator tree is dropped after one - batching the guarded temps last
        // instead would silently reverse two temps' destruction order within a statement.
        std::optional<llvm::DominatorTree> domTree;
        for (auto& t : temps)
        {
            if (t.Alloca == nullptr || !IsInsertBlockLive()) continue;
            if (!OwnedTempDominatesHere(t.Block, builder->GetInsertBlock(), domTree)) continue; // dominance safety
            EmitOwnedStructTempFree(t);
            if (t.LiveFlag != nullptr) domTree.reset();   // new blocks invalidate the cached tree
        }
    }

void LLVMBackend::EmitOwnedPtrTempFree(llvm::Value* ptrVal, const std::string& typeName,
                                       uint64_t allocAlign, llvm::Value* rawArrayCount,
                                       llvm::Value* releaseGate)
{
        // A `move IFace` fat temp: the vtable dtor slot + operator delete, null-data safe.
        if (ptrVal->getType() == GetFatPtrType() && releaseGate == nullptr)
        {
            DeleteInterfaceValue(ptrVal, typeName, nullptr);
            return;
        }
        if (releaseGate != nullptr)
        {
            // Skipped unless the post-link proof stored true into the gate slot.
            auto* fn = builder->GetInsertBlock()->getParent();
            auto* open = builder->CreateLoad(builder->getInt1Ty(), releaseGate, "tmpptr.gate");
            auto* freeBB = llvm::BasicBlock::Create(*context, "tmpptr.gated", fn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "tmpptr.gate.done", fn);
            builder->CreateCondBr(open, freeBB, doneBB);
            builder->SetInsertPoint(freeBB);
            EmitOwnedPtrTempFree(ptrVal, typeName, allocAlign, rawArrayCount);
            if (IsInsertBlockLive()) builder->CreateBr(doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(ptrVal->getType());
        if (ptrTy == nullptr) return;
        // A C++-allocated pointee is released exactly as an owning slot at scope exit is (virtual
        // deleting dtor, or dtor + the paired class / global operator delete), so spill and reuse it.
        if (CxxClassUsesCxxAllocator(typeName))
        {
            NamedVariable slotVar;
            slotVar.TypeAndValue = TypeAndValue{ .TypeName = typeName, .Pointer = true };
            slotVar.BaseType = ptrTy;
            slotVar.Storage = AllocaAtEntry(ptrTy, nullptr, "tmpptr.cxx");
            slotVar.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::RawArrayLength, rawArrayCount);
            slotVar.AllocAlignment = allocAlign;
            builder->CreateStore(ptrVal, slotVar.Storage);
            EmitOwningPtrCleanup(slotVar);
            return;
        }
        auto* isNull = builder->CreateICmpEQ(ptrVal, llvm::ConstantPointerNull::get(ptrTy));
        auto* cleanupBB = llvm::BasicBlock::Create(*context, "tmpptr.cleanup", builder->GetInsertBlock()->getParent());
        auto* afterBB   = llvm::BasicBlock::Create(*context, "tmpptr.after",   builder->GetInsertBlock()->getParent());
        builder->CreateCondBr(isNull, afterBB, cleanupBB);

        builder->SetInsertPoint(cleanupBB);
        NamedVariable tempVar;
        EmitOwningPtrDestructor(tempVar, ptrVal, typeName, rawArrayCount);

        // Over-aligned blocks come from the aligned allocator and must be freed through
        // __delete_aligned - the same rule as EmitOwningPtrCleanup and the `delete` site.
        auto* voidPtr = builder->CreateBitCast(ptrVal, cflat_llvm::PointerTo(builder->getInt8Ty()));
        uint64_t effAlign = allocAlign;
        if (!typeName.empty())
        {
            TypeAndValue tv{ .TypeName = typeName };
            llvm::Type* t = GetType(tv);
            if (t != nullptr && t->isSized())
                effAlign = std::max(effAlign, GetEffectiveAlignmentForType(typeName, t));
        }
        llvm::Function* del = effAlign > kDefaultNewAlign
            ? GetFunction("__delete_aligned") : GetFunction("operator delete");
        if (del)
            builder->CreateCall(del->getFunctionType(), del, { voidPtr });

        builder->CreateBr(afterBB);
        builder->SetInsertPoint(afterBB);
    }

void LLVMBackend::HoldOwnedTempsSince(const OwnedTempMark& mark, size_t frame)
{
        if (!IsInsertBlockLive() || frame >= stackNamedVariable.size()) return;
        NoteNativeCtorResultRelocations();
        ClaimIntLaunderedPtrTemps(mark.Ptrs, nullptr);
        ReverseFullExprTemps(pendingOwnedStructTemps, mark.Structs);
        auto held = std::make_shared<ScopeHeldTemps>();
        std::optional<llvm::DominatorTree> domTree;
        auto dominates = [&](llvm::BasicBlock* bb) {
            return OwnedTempDominatesHere(bb, builder->GetInsertBlock(), domTree);
        };
        for (size_t i = mark.Strings; i < pendingOwnedStringTemps.size(); ++i)
            if (pendingOwnedStringTemps[i].first != nullptr && dominates(pendingOwnedStringTemps[i].second))
                held->Strings.push_back(pendingOwnedStringTemps[i]);
        for (size_t i = mark.Closures; i < pendingOwnedClosureTemps.size(); ++i)
            if (pendingOwnedClosureTemps[i].first != nullptr && dominates(pendingOwnedClosureTemps[i].second))
                held->Closures.push_back(pendingOwnedClosureTemps[i]);
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
            if (pendingOwnedStructTemps[i].Alloca != nullptr && dominates(pendingOwnedStructTemps[i].Block))
                held->Structs.push_back(pendingOwnedStructTemps[i]);
        for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); ++i)
            if (pendingOwnedPtrTemps[i].Value != nullptr && dominates(pendingOwnedPtrTemps[i].Block))
                held->Ptrs.push_back(pendingOwnedPtrTemps[i]);
        pendingOwnedStringTemps.resize(std::min(mark.Strings, pendingOwnedStringTemps.size()));
        pendingOwnedClosureTemps.resize(std::min(mark.Closures, pendingOwnedClosureTemps.size()));
        pendingOwnedStructTemps.erase(pendingOwnedStructTemps.begin()
            + std::min(mark.Structs, pendingOwnedStructTemps.size()), pendingOwnedStructTemps.end());
        pendingOwnedPtrTemps.erase(pendingOwnedPtrTemps.begin()
            + std::min(mark.Ptrs, pendingOwnedPtrTemps.size()), pendingOwnedPtrTemps.end());
        if (held->Strings.empty() && held->Closures.empty() && held->Structs.empty() && held->Ptrs.empty())
            return;
        stackNamedVariable[frame].heldTemps = std::move(held);
    }

void LLVMBackend::EmitScopeHeldTemps(const ScopeHeldTemps& held)
{
        for (const auto& [value, bb] : held.Strings)
            if (IsInsertBlockLive()) EmitOwnedStringTempFree(value);
        for (const auto& [value, bb] : held.Closures)
            if (IsInsertBlockLive()) EmitOwnedClosureTempFree(value);
        for (const auto& t : held.Structs)
            if (IsInsertBlockLive()) EmitOwnedStructTempFree(t);
        // Last: a pointer free opens blocks.
        for (const auto& t : held.Ptrs)
        {
            if (!IsInsertBlockLive()) break;
            if (t.ConditionalSlot != nullptr) EmitOwnedConditionalPtrTempFree(t);
            else EmitOwnedPtrTempFree(t.Value, t.TypeName, t.AllocAlign, t.RawArrayCount, t.ReleaseGate);
        }
    }

void LLVMBackend::FlushOwnedPtrTemps()
{
        if (pendingOwnedPtrTemps.empty()) return;
        ClaimIntLaunderedPtrTemps(0, nullptr);

        auto temps = std::move(pendingOwnedPtrTemps);
        pendingOwnedPtrTemps.clear();
        for (auto& t : temps)
        {
            if (t.Value == nullptr || !IsInsertBlockLive()) continue;
            std::optional<llvm::DominatorTree> domTree;
            if (!OwnedTempDominatesHere(t.Block, builder->GetInsertBlock(), domTree)) continue; // dominance safety
            if (t.ConditionalSlot != nullptr) EmitOwnedConditionalPtrTempFree(t);
            else EmitOwnedPtrTempFree(t.Value, t.TypeName, t.AllocAlign, t.RawArrayCount, t.ReleaseGate);
        }
    }

bool LLVMBackend::BorrowedOwningStructTempQualifies(const NamedVariable& arg, bool fromTernaryArm)
{
        const std::string& typeName = arg.TypeAndValue.TypeName;
        if (arg.Primary == nullptr || arg.Storage != nullptr || arg.BaseType == nullptr) return false;
        // A CFlat brace argument is loaded from its construction slot rather than a call result.
        if (!arg.IsCFlatBraceInitTemp && !IsProducedTempValue(arg.Primary)) return false;
        // A ternary PHI is registered per produced arm while the argument is parsed. Do not
        // register the joined value again when the call lowering sees the same argument.
        if (!fromTernaryArm && llvm::isa<llvm::PHINode>(arg.Primary)) return false;
        if (!arg.BaseType->isStructTy() || arg.Primary->getType() != arg.BaseType) return false;
        if (arg.TypeAndValue.Pointer || arg.TypeAndValue.IsAlias || arg.FromOwningTempField) return false;
        if (typeName.empty() || typeName == "string" || typeName == "__closure_fat_ptr") return false;
        if (!IsOwningValueType(typeName)) return false;
        return GetType(arg.TypeAndValue) == arg.BaseType;
    }

// The home of a temporary operator receiver: a lowered C++-field holder's sret slot, which the
// by-value call path hands to the callee, else a copy.
llvm::Value* LLVMBackend::OperatorReceiverTempSlot(const NamedVariable& arg)
{
    if (!BorrowedOwningStructTempQualifies(arg, true)) return nullptr;
    const std::string& typeName = arg.TypeAndValue.TypeName;
    if (IsLoweredCFlatOnlyStruct(typeName) && HasForeignNontrivialCxxField(typeName))
        if (auto* result = LoweredSretTempOf(arg.Primary, arg.BaseType))
            return result;
    auto* tempAlloca = AllocaAtEntry(arg.BaseType, nullptr, "argtemp");
    builder->CreateStore(arg.Primary, tempAlloca);
    return tempAlloca;
}

void LLVMBackend::OwnOperatorReceiverTemp(llvm::Value* slot, const std::string& typeName,
                                          const llvm::Value* made)
{
    if (slot != nullptr && std::none_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
            [&](const PendingOwnedStructTemp& e) { return e.Alloca == slot; }))
        RegisterOwnedArgumentTemp(slot, typeName, made);
}

bool LLVMBackend::IsNativeOperandStruct(const std::string& typeName)
{
    if (typeName.empty()) return false;
    const std::string resolved = ResolveTypeAlias(typeName);
    return resolved != "string" && resolved != "__closure_fat_ptr" && resolved != "__iface_fat_ptr"
        && dataStructures.count(resolved) != 0 && !IsCxxRecord(resolved)
        && !IsLoweredCFlatOnlyStruct(resolved);
}

void LLVMBackend::NoteOperandSource(llvm::Value* value, const NamedVariable& source)
{
    if (value == nullptr || !value->getType()->isStructTy() || llvm::isa<llvm::Constant>(value)
        || source.TypeAndValue.Pointer
        || (source.TypeAndValue.TypeName != "string" && !IsNativeOperandStruct(source.TypeAndValue.TypeName)))
        return;
    // The innermost expression that produced the value is its source: a wrapper (parentheses) does
    // not replace it, as a call argument's parentheses are transparent. A written `move` does.
    OperandSourceMap& sources = OperandSources();
    auto found = sources.find(value);
    if (found != sources.end() && (found->second.IsExplicitMove || !source.IsExplicitMove))
        return;
    NamedVariable& noted = sources[value] = source;
    StampCallArgument(noted);
}

void LLVMBackend::NoteOperandTempRegistered(llvm::Value* value, const std::string& typeName)
{
    if (value == nullptr || !IsNativeOperandStruct(typeName)) return;
    NamedVariable& source = OperandSources()[value];
    source.TypeAndValue.TypeName = typeName;
    source.TernaryTempAlreadyRegistered = true;
}

void LLVMBackend::CopyConsumeFacts(NamedVariable& argument, const NamedVariable& source)
{
    argument.ConsumeMark = source.ConsumeMark;
    argument.MoveEventMark = source.MoveEventMark;
    argument.ConsumeContext = source.ConsumeContext;
    argument.ConsumeName = source.ConsumeName;
    argument.ConsumePath = source.ConsumePath;
    argument.ConsumeBorrowed = source.ConsumeBorrowed;
}

// The ownership facts of one expression result, as both a function-call argument and an operator
// operand carry them into CreateOverloadedFunctionCall.
void LLVMBackend::CopyArgumentOwnershipFacts(NamedVariable& argument, const NamedVariable& source)
{
    CopyConsumeFacts(argument, source);
    argument.FromOwningTempField = source.FromOwningTempField;
    argument.OwningTempParent = source.OwningTempParent;
    argument.MovableTempField = source.MovableTempField;
    if (source.RarePtrs.engaged() || argument.RarePtrs.engaged())
    {
        argument.RarePtrs.mut().MoveTempStructAlloca = source.RarePtrs.get().MoveTempStructAlloca;
        argument.RarePtrs.mut().MoveTempStructType = source.RarePtrs.get().MoveTempStructType;
        argument.RarePtrs.mut().MoveTempFieldIndex = source.RarePtrs.get().MoveTempFieldIndex;
        argument.RarePtrs.mut().NullConditionalBorrowStorage = source.RarePtrs.get().NullConditionalBorrowStorage;
    }
    argument.TernaryTempAlreadyRegistered = source.TernaryTempAlreadyRegistered;
    argument.ConditionalMoveSources = source.ConditionalMoveSources;
    argument.RootIsBorrowedThisField = source.RootIsBorrowedThisField;
    argument.ThisFieldPath = source.ThisFieldPath;
    argument.CallerName = source.CallerName;
    argument.PointeeMove = source.IsExplicitMove && source.PointeeMove;
    // The field name and moved set mark only the moved sub-path, not the whole base variable.
    argument.FieldName = source.FieldName;
    argument.MovePathKey = source.MovePathKey;
    argument.MovePathHasDynamicIndex = source.MovePathHasDynamicIndex;
    argument.FieldPathText = source.FieldPathText;
    argument.FieldPathRoot = source.FieldPathRoot;
    argument.IsNullConditionalOwningValue = source.IsNullConditionalOwningValue;
    argument.MovedFields = source.MovedFields;
    // Storage and ownership so move-param zeroing works at the call site.
    argument.Storage = source.Storage;
    argument.IsStaticLocal = source.IsStaticLocal;
    if (source.RareFields.engaged() || argument.RareFields.engaged())
        argument.RareFields.mut().MoveSourcePathKey = source.RareFields.get().MoveSourcePathKey;
    argument.IsOwning = source.IsOwning;
    argument.OwnsInterfaceBox = source.OwnsInterfaceBox;
    argument.IsAdoptable = source.IsAdoptable;
    argument.IsOwningString = source.IsOwningString;
    argument.IsOwningStruct = source.IsOwningStruct;
    argument.AllocatedByRawNewArray = source.AllocatedByRawNewArray;
    argument.IsCoreUniqueRelease = source.IsCoreUniqueRelease;
    // Explicit 'move' at the call site: move-overload selection and the borrow-param diagnostic.
    argument.IsExplicitMove = source.IsExplicitMove;
    argument.IsDirectMoveCall = source.IsDirectMoveCall;
    argument.IsMoveCallResultJoin = source.IsMoveCallResultJoin;
    argument.IsMovedArmCallResultJoin = source.IsMovedArmCallResultJoin;
    argument.IsRvalue = source.IsRvalue;
}

void LLVMBackend::ApplyOperandSource(NamedVariable& argument)
{
    llvm::Value* value = argument.Primary;
    if (value == nullptr || !value->getType()->isStructTy()) return;
    // A `string` operand takes only its consume marks: `+` borrows it until the call.
    if (argument.TypeAndValue.TypeName == "string" && operandSources_)
    {
        if (auto found = operandSources_->find(value); found != operandSources_->end())
            CopyConsumeFacts(argument, found->second);
        return;
    }
    if (!IsNativeOperandStruct(argument.TypeAndValue.TypeName))
        return;
    // A lowering that already spilled and registered this temporary owns it.
    if (argument.TernaryTempAlreadyRegistered && argument.Storage != nullptr) return;
    llvm::Value* const loweredStorage = argument.Storage;
    const bool produced = IsProducedTempValue(value);
    OperandSourceMap& sources = OperandSources();
    auto found = sources.find(value);
    if (found != sources.end()
        && ResolveTypeAlias(found->second.TypeAndValue.TypeName) == ResolveTypeAlias(argument.TypeAndValue.TypeName))
    {
        const bool explicitMove = argument.IsExplicitMove;
        const std::string callerName = argument.CallerName;
        CopyArgumentOwnershipFacts(argument, found->second);
        argument.IsBorrowed = false;    // the right operand's spill mark; a call argument carries none
        argument.IsExplicitMove = argument.IsExplicitMove || explicitMove;
        if (argument.CallerName.empty()) argument.CallerName = callerName;
    }
    else if (produced)
        argument.IsRvalue = true;
    // A produced value has no home but the one its source named, or a slot already owned (a temporary
    // receiver): any other spill made while lowering the operator is not storage.
    if (found == sources.end() || found->second.Storage == nullptr)
        argument.Storage = produced && !IsOwnedStructTempSince(OwnedTempMark{}, loweredStorage)
            ? nullptr : loweredStorage;
}

bool LLVMBackend::IsOwnedTempAddress(const llvm::Value* address) const
{
    while (auto* gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(address))
        address = gep->getPointerOperand();
    if (address == nullptr) return false;
    for (const auto& temp : pendingOwnedStructTemps)
        if (temp.Alloca == address) return true;
    for (const auto& entry : armOwnedSlots_)
        if (entry.second == address) return true;
    return false;
}

bool LLVMBackend::IsTemporaryHome(const llvm::Value* slot) const
{
    if (auto* join = llvm::dyn_cast_or_null<llvm::PHINode>(slot))
        return llvm::all_of(join->incoming_values(),
            [this](const llvm::Value* incoming) { return IsTemporaryHome(incoming); });
    return slot != nullptr && IsOwnedTempAddress(slot);
}

llvm::Value* LLVMBackend::FindOperandHome(llvm::Value* value)
{
    if (value == nullptr || llvm::isa<llvm::Constant>(value)
        || !(value->getType()->isStructTy() || value->getType()->isArrayTy()))
        return nullptr;
    if (llvm::Value* slot = FindArmOwnedSlot(value)) return slot;
    // A whole imported C++ prvalue keeps C++'s own copy / elision rules; only its subobjects bind.
    auto* st = llvm::dyn_cast<llvm::StructType>(value->getType());
    const bool cxxRecord = st != nullptr && st->hasName() && IsCxxRecord(st->getName().str());
    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        if (IsOwnedTempAddress(load->getPointerOperand())
            && (!cxxRecord || llvm::isa<llvm::GEPOperator>(load->getPointerOperand())))
            return load->getPointerOperand();
    if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value))
        if (llvm::Value* base = FindOperandHome(extract->getAggregateOperand()))
        {
            std::vector<llvm::Value*> indices{ builder->getInt32(0) };
            for (unsigned index : extract->getIndices()) indices.push_back(builder->getInt32(index));
            return builder->CreateInBoundsGEP(extract->getAggregateOperand()->getType(), base, indices, "homeaddr");
        }
    if (cxxRecord) return nullptr;
    for (auto* user : value->users())
        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            store != nullptr && store->getValueOperand() == value)
            for (const auto& temp : pendingOwnedStructTemps)
                if (temp.Alloca == store->getPointerOperand()) return store->getPointerOperand();
    return nullptr;
}

llvm::Value* LLVMBackend::FindOperandHomeInBlock(llvm::Value* value, llvm::Instruction* before)
{
    if (before == nullptr) return nullptr;
    const auto savedIP = builder->saveIP();
    builder->SetInsertPoint(before);
    llvm::Value* home = FindOperandHome(value);
    builder->restoreIP(savedIP);
    return home;
}

llvm::Value* LLVMBackend::RegisterBorrowedOwningStructTemp(const NamedVariable& arg, bool fromTernaryArm)
{
        if (!BorrowedOwningStructTempQualifies(arg, fromTernaryArm)) return nullptr;

        auto* tempAlloca = AllocaAtEntry(arg.BaseType, nullptr, "argtemp");
        builder->CreateStore(arg.Primary, tempAlloca);
        RegisterOwnedArgumentTemp(tempAlloca, arg.TypeAndValue.TypeName, arg.Primary);
        return tempAlloca;
    }

bool LLVMBackend::RegisterBorrowedInterfaceArgTemp(const NamedVariable& arg, const TypeAndValue& param,
                                                   const llvm::Function* lateCallee, unsigned argIndex,
                                                   const llvm::Value* fnValueStorage)
{
        // An unadopted `move IFace` result, or a `new C` / `move C*` result boxed for the call, in a plain
        // BORROW interface slot: nothing else frees it.
        if (!param.IsFatInterfaceValue() || param.IsMove || param.IsAdopt || param.IsUnique
            || param.IsOwningSink || OwningSinkConsumesConcrete(param)
            || InterfaceParamConsumesOwnership(param))
            return false;
        // A boxed join that owns one arm only: no later proof can gate it, so it is freed on this one.
        if (lateCallee == nullptr && fnValueStorage == nullptr && ReclaimLentJoinTemps(arg.Primary)) return true;
        if (!IsOwningInterfaceTempValue(arg.Primary) && !IsOwningPtrTempValue(arg.Primary)) return false;
        if (lateCallee != nullptr) RegisterDeferredCallReleaseGate(arg.Primary, *lateCallee, argIndex);
        else if (fnValueStorage != nullptr)
        {
            const OwnedReturnReleaseTemp* entry = FindOwnedReturnEntry(arg.Primary);
            RegisterFunctionValueReleaseGate(arg.Primary, fnValueStorage, argIndex,
                entry == nullptr || !entry->IsOwningInterface || entry->IsBoxedClassJoin);
        }
        else RegisterOwnedPtrTemp(arg.Primary);
        return true;
    }

void LLVMBackend::RegisterBorrowedByValueArgTemp(const NamedVariable& arg, const TypeAndValue& param)
{
        bool ternaryJoinNeedsRegistration = arg.Primary != nullptr
            && llvm::isa<llvm::PHINode>(arg.Primary)
            && !arg.TernaryTempAlreadyRegistered;
        const bool loweredSretPassedByValue = IsLoweredCFlatOnlyStruct(param.TypeName)
            && arg.TypeAndValue.TypeName == param.TypeName
            && LoweredSretTempOf(arg.Primary,
                                 arg.Primary != nullptr ? arg.Primary->getType() : nullptr) != nullptr;
        if (!loweredSretPassedByValue)
            RegisterBorrowedOwningStructTemp(arg, ternaryJoinNeedsRegistration);
    }

bool LLVMBackend::AdoptTernaryArmStructTemps(llvm::PHINode* join)
{
        if (join == nullptr) return false;
        std::vector<size_t> armEntries;
        for (llvm::Value* incoming : join->incoming_values())
        {
            // A null owner has no temporary; its zero store would match another arm's cleared slot.
            if (auto* constant = llvm::dyn_cast<llvm::Constant>(incoming);
                constant != nullptr && constant->isNullValue())
                continue;
            bool found = false;
            for (size_t i = 0; i < pendingOwnedStructTemps.size() && !found; ++i)
                if (pendingOwnedStructTemps[i].Alloca != nullptr)  // released in place
                    for (auto* user : pendingOwnedStructTemps[i].Alloca->users())
                        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                            store != nullptr && store->getValueOperand() == incoming
                            && store->getPointerOperand() == pendingOwnedStructTemps[i].Alloca)
                        {
                            armEntries.push_back(i);
                            found = true;
                            break;
                        }
            if (!found) return false;
        }
        std::sort(armEntries.begin(), armEntries.end());
        armEntries.erase(std::unique(armEntries.begin(), armEntries.end()), armEntries.end());
        for (auto it = armEntries.rbegin(); it != armEntries.rend(); ++it)
            pendingOwnedStructTemps.erase(pendingOwnedStructTemps.begin() + static_cast<long>(*it));
        return true;
    }

void LLVMBackend::AdoptTernaryArmTempsForSink(const NamedVariable& arg)
{
        // Only a join the parse registered per arm has entries to drop; other values pass through.
        if (!arg.TernaryTempAlreadyRegistered || arg.Primary == nullptr) return;
        if (auto* join = llvm::dyn_cast<llvm::PHINode>(arg.Primary)) AdoptTernaryArmStructTemps(join);
    }

void LLVMBackend::UnregisterOwnedStructTempsHolding(llvm::Value* value)
{
        if (value == nullptr) return;
        std::erase_if(pendingOwnedStructTemps, [&](const PendingOwnedStructTemp& e) {
            if (e.Alloca == nullptr) return false;
            for (auto* user : e.Alloca->users())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getValueOperand() == value
                    && store->getPointerOperand() == e.Alloca)
                    return true;
            return false;
        });
    }

void LLVMBackend::RegisterBorrowedOwningStructTempAt(const NamedVariable& arg, llvm::Value* slot,
                                                     bool fromTernaryArm)
{
        // The alias-by-pointer arg path already spilled the rvalue into `slot`; registering that
        // very slot (instead of a second copy) is what keeps the temp destructed exactly once.
        if (slot == nullptr || !BorrowedOwningStructTempQualifies(arg, fromTernaryArm)) return;
        // A lowered sret source the ledger already owns (a direct argument the parser registered for
        // unwind cover) stays the one owner; the borrowed copy must not destroy the same object again.
        if (auto* produced = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
            produced != nullptr && IsLoweredCFlatOnlyStruct(arg.TypeAndValue.TypeName)
            && HasForeignNontrivialCxxField(arg.TypeAndValue.TypeName)
            && std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [&](const PendingOwnedStructTemp& e) { return e.Alloca == produced->getPointerOperand(); }))
            return;
        RegisterOwnedArgumentTemp(slot, arg.TypeAndValue.TypeName, arg.Primary);
    }

LLVMBackend::OwnedTempMark LLVMBackend::MarkOwnedTemps() const
{
        return { pendingOwnedStringTemps.size(), pendingOwnedClosureTemps.size(),
                 pendingOwnedStructTemps.size(), pendingOwnedPtrTemps.size(), ownedNewTemps_.size() };
    }

void LLVMBackend::DropNonCxxOwnedTempsSince(const OwnedTempMark& mark)
{
        // Keep only C++-holder struct temps; every other entry since `mark` is forgotten.
        pendingOwnedStringTemps.erase(pendingOwnedStringTemps.begin() + mark.Strings,
            pendingOwnedStringTemps.end());
        pendingOwnedClosureTemps.erase(pendingOwnedClosureTemps.begin() + mark.Closures,
            pendingOwnedClosureTemps.end());
        auto structTempsEnd = std::remove_if(pendingOwnedStructTemps.begin() + mark.Structs,
            pendingOwnedStructTemps.end(), [&](const PendingOwnedStructTemp& temp) {
                return !HasCxxClassMember(temp.TypeName);
            });
        pendingOwnedStructTemps.erase(structTempsEnd, pendingOwnedStructTemps.end());
        pendingOwnedPtrTemps.erase(pendingOwnedPtrTemps.begin() + mark.Ptrs,
            pendingOwnedPtrTemps.end());
        ownedNewTemps_.erase(ownedNewTemps_.begin() + mark.NewPtrs, ownedNewTemps_.end());
    }

bool LLVMBackend::AddressDerivesFromOwnedStructTempSince(const OwnedTempMark& mark,
                                                          llvm::Value* address) const
{
        if (address == nullptr) return false;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
        {
            const auto& temp = pendingOwnedStructTemps[i];
            if (temp.Alloca == nullptr || !IsCxxRecord(temp.TypeName)) continue;
            if (AddressDerivesFromTemp(address, true,
                    [&](llvm::Value* base) { return base == temp.Alloca; }, FindJoinOf, this))
                return true;
        }
        return false;
    }

bool LLVMBackend::ExtendCxxStructTempsToScopeSince(const OwnedTempMark& mark,
                                                    llvm::Value* address)
{
        if (address == nullptr) return false;
        std::vector<llvm::Value*> slots;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
        {
            const auto& temp = pendingOwnedStructTemps[i];
            if (temp.Alloca == nullptr || !IsCxxRecord(temp.TypeName)) continue;
            if (AddressDerivesFromTemp(address, true,
                    [&](llvm::Value* base) { return base == temp.Alloca; }, FindJoinOf, this))
                slots.push_back(temp.Alloca);
        }
        bool extended = false;
        for (llvm::Value* slot : slots)
        {
            auto it = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                [&](const PendingOwnedStructTemp& temp) { return temp.Alloca == slot; });
            if (it == pendingOwnedStructTemps.end()) continue;
            const PendingOwnedStructTemp temp = *it;
            if (!ExtendOwnedStructTempToScope(temp)) continue;
            it->Alloca = nullptr;
            extended = true;
        }
        return extended;
    }

// A ternary arm's block is still open while its temp is hoisted (the join branch comes later), so
// there is no terminator to insert before: append to the block instead.
static void SetInsertBeforeTerminatorOrEnd(llvm::IRBuilderBase& ir, llvm::BasicBlock* block)
{
        if (auto* term = cflat_llvm::GetTerminatorOrNull(block))
            ir.SetInsertPoint(term);
        else
            ir.SetInsertPoint(block);
}

void LLVMBackend::HoistOwnedPtrTempsForAddress(const OwnedTempMark& mark, llvm::Value* address,
                                                llvm::BasicBlock* hoistTo, bool includeBareNew)
{
        if (address == nullptr || hoistTo == nullptr) return;
        for (size_t i = includeBareNew ? mark.NewPtrs : ownedNewTemps_.size();
             i < ownedNewTemps_.size(); ++i)
        {
            llvm::Value* value = ownedNewTemps_[i].Value;
            if (AddressDerivesFromTemp(address, /*includeSelf*/ true,
                    [&](llvm::Value* base) { return base == value; }, FindJoinOf, this))
                RegisterOwnedPtrTemp(value);
        }
        for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); )
        {
            auto temp = pendingOwnedPtrTemps[i];
            if (temp.Value == nullptr
                || !AddressDerivesFromTemp(address, /*includeSelf*/ true,
                    [&](llvm::Value* base) { return base == temp.Value; }, FindJoinOf, this))
            {
                ++i;
                continue;
            }
            auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(temp.Value->getType());
            if (ptrTy == nullptr) { ++i; continue; }
            const bool wasHoisted = temp.ConditionalSlot != nullptr;
            if (!wasHoisted)
                temp.ConditionalSlot = AllocaAtEntry(ptrTy, nullptr, "tmpptr.arm");
            {
                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                SetInsertBeforeTerminatorOrEnd(*builder, hoistTo);
                builder->CreateStore(llvm::ConstantPointerNull::get(ptrTy), temp.ConditionalSlot);
            }
            if (!wasHoisted)
            {
                auto* valueInst = llvm::dyn_cast<llvm::Instruction>(temp.Value);
                if (auto* invoke = llvm::dyn_cast_or_null<llvm::InvokeInst>(valueInst))
                {
                    llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                    SetInsertBeforeTerminatorOrEnd(*builder, invoke->getNormalDest());
                    builder->CreateStore(temp.Value, temp.ConditionalSlot);
                }
                else if (valueInst != nullptr && valueInst->getParent() != builder->GetInsertBlock()
                    && cflat_llvm::GetTerminatorOrNull(valueInst->getParent()) != nullptr)
                {
                    llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                    SetInsertBeforeTerminatorOrEnd(*builder, valueInst->getParent());
                    builder->CreateStore(temp.Value, temp.ConditionalSlot);
                }
                else builder->CreateStore(temp.Value, temp.ConditionalSlot);
            }
            // An arm-local count does not dominate the statement end either: it travels in a slot.
            auto* countInst = llvm::dyn_cast_or_null<llvm::Instruction>(temp.RawArrayCount);
            if (!wasHoisted && countInst != nullptr)
            {
                temp.ConditionalCountSlot = AllocaAtEntry(countInst->getType(), nullptr, "tmpptr.arm.count");
                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                if (auto next = countInst->getInsertionPointAfterDef())
                    builder->SetInsertPoint(countInst->getParent(), *next);
                else
                    builder->SetInsertPoint(countInst->getParent());
                builder->CreateStore(countInst, temp.ConditionalCountSlot);
            }
            temp.Block = hoistTo;
            pendingOwnedPtrTemps[i] = temp;
            ++i;
        }
    }

void LLVMBackend::EmitOwnedConditionalPtrTempFree(const PendingOwnedPtrTemp& temp)
{
        if (temp.ConditionalSlot == nullptr || !IsInsertBlockLive()) return;
        auto* slot = llvm::cast<llvm::AllocaInst>(temp.ConditionalSlot);
        if (slot->getAllocatedType() == GetFatPtrType())
        {
            // A fat interface receiver: zero the slot, then the null-data-safe interface free.
            auto* fatVal = builder->CreateLoad(GetFatPtrType(), temp.ConditionalSlot, "iface.recv.value");
            builder->CreateStore(llvm::ConstantAggregateZero::get(GetFatPtrType()), temp.ConditionalSlot);
            DeleteInterfaceValue(fatVal, temp.TypeName, nullptr);
            return;
        }
        auto* ptrTy = llvm::cast<llvm::PointerType>(slot->getAllocatedType());
        auto* value = builder->CreateLoad(ptrTy, temp.ConditionalSlot, "tmpptr.arm.value");
        builder->CreateStore(llvm::ConstantPointerNull::get(ptrTy), temp.ConditionalSlot);
        llvm::Value* count = temp.RawArrayCount;
        if (temp.ConditionalCountSlot != nullptr)
            count = builder->CreateLoad(llvm::cast<llvm::AllocaInst>(temp.ConditionalCountSlot)->getAllocatedType(),
                                        temp.ConditionalCountSlot, "tmpptr.arm.count.value");
        EmitOwnedPtrTempFree(value, temp.TypeName, temp.AllocAlign, count, temp.ReleaseGate);
    }

void LLVMBackend::EmitOwnedStructTempFree(const PendingOwnedStructTemp& temp)
{
        auto* dtor = GetOrCreateFullDestructor(temp.TypeName);
        if (dtor == nullptr || temp.Alloca == nullptr) return;
        struct UnwindConsumedScope
        {
            std::vector<llvm::Value*>& Values;
            llvm::Value* Value;
            bool Added;
            UnwindConsumedScope(std::vector<llvm::Value*>& values, llvm::Value* value)
                : Values(values), Value(value),
                  Added(std::find(values.begin(), values.end(), value) == values.end())
            {
                if (Added) Values.push_back(Value);
            }
            ~UnwindConsumedScope()
            {
                if (!Added) return;
                auto it = std::find(Values.rbegin(), Values.rend(), Value);
                if (it != Values.rend()) Values.erase(std::next(it).base());
            }
        };
        auto emitDtor = [&](llvm::Value* address) {
            UnwindConsumedScope consumed(unwindCallConsumedTemps_, temp.Alloca);
            CreateCallOrInvoke(dtor->getFunctionType(), dtor, { address },
                               IsCxxRecord(temp.TypeName));
        };
        auto destroy = [&] {
            auto* array = temp.ArrayCount != 0 ? llvm::dyn_cast<llvm::AllocaInst>(temp.Alloca) : nullptr;
            if (array == nullptr)
            {
                emitDtor(temp.Alloca);
                return;
            }
            for (uint64_t k = temp.ArrayCount; k-- > 0;)
                builder->CreateCall(dtor->getFunctionType(), dtor, { builder->CreateInBoundsGEP(
                    array->getAllocatedType(), array, { builder->getInt64(0), builder->getInt64(k) },
                    "brace.list.element") });
        };
        if (temp.LiveFlag == nullptr)
        {
            destroy();
            return;
        }
        // A hoisted temp is destructed here on EVERY path, so the flag is what says the arm
        // actually ran: a user destructor body dereferences its fields without a null check.
        auto* fn      = builder->GetInsertBlock()->getParent();
        auto* liveBB  = llvm::BasicBlock::Create(*context, "owntemp.live",  fn);
        auto* afterBB = llvm::BasicBlock::Create(*context, "owntemp.after", fn);
        auto* flag    = builder->CreateLoad(builder->getInt1Ty(), temp.LiveFlag);
        builder->CreateCondBr(flag, liveBB, afterBB);
        builder->SetInsertPoint(liveBB);
        destroy();
        builder->CreateStore(builder->getInt1(false), temp.LiveFlag);
        builder->CreateBr(afterBB);
        builder->SetInsertPoint(afterBB);
    }

bool LLVMBackend::HoistOwnedStructTempTo(PendingOwnedStructTemp& temp, llvm::BasicBlock* hoistTo)
{
        if (hoistTo == nullptr || cflat_llvm::GetTerminatorOrNull(hoistTo) == nullptr) return false;
        if (!IsInsertBlockLive()) return false;   // no live point in the arm to set the flag from
        auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(temp.Alloca);
        if (alloca == nullptr || alloca->getFunction() != hoistTo->getParent()) return false;
        // Only an ENTRY-block alloca provably dominates the join; anything else (a loop-body
        // alloca) would name storage the resume block cannot reach.
        if (alloca->getParent() != &alloca->getFunction()->getEntryBlock()) return false;
        if (temp.Block == hoistTo) return true;

        auto* saveBlock = builder->GetInsertBlock();
        auto savePoint  = builder->GetInsertPoint();
        // First hoist only - re-hoisting to an ENCLOSING branch must not re-arm the flag, since
        // that arm can run without this one (a '??' fallback nested in a taken '?:' arm).
        if (temp.LiveFlag == nullptr)
        {
            temp.LiveFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr, "owntemp.livef");
            builder->CreateStore(builder->getInt1(true), temp.LiveFlag);
        }
        builder->SetInsertPoint(cflat_llvm::GetTerminatorOrNull(hoistTo));
        builder->CreateStore(llvm::Constant::getNullValue(alloca->getAllocatedType()), alloca);
        builder->CreateStore(builder->getInt1(false), temp.LiveFlag);
        if (saveBlock != nullptr) builder->SetInsertPoint(saveBlock, savePoint);
        temp.Block = hoistTo;
        return true;
    }

bool LLVMBackend::HoistOwnedStringTempTo(llvm::Value* value, llvm::BasicBlock* hoistTo)
{
        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (value == nullptr || strTy == nullptr || value->getType() != strTy) return false;
        if (hoistTo == nullptr || cflat_llvm::GetTerminatorOrNull(hoistTo) == nullptr) return false;
        auto* inst = llvm::dyn_cast<llvm::Instruction>(value);
        if (inst == nullptr || inst->getFunction() != hoistTo->getParent()) return false;
        if (inst->isTerminator() || inst->getNextNode() == nullptr) return false;
        EnsureStringDtorRegistered();
        auto it = dataStructures.find("string");
        if (it == dataStructures.end() || it->second.Destructor == nullptr) return false;

        auto* saveBlock = builder->GetInsertBlock();
        auto  savePoint = builder->GetInsertPoint();
        auto* slot = AllocaAtEntry(strTy, nullptr, "nc.strtmp");
        // Zero it in the dominating block: on the short-circuit path the store below never runs,
        // and a zeroed string makes the destructor a no-op.
        builder->SetInsertPoint(cflat_llvm::GetTerminatorOrNull(hoistTo));
        builder->CreateStore(llvm::Constant::getNullValue(strTy), slot);
        builder->SetInsertPoint(inst->getNextNode());
        builder->CreateStore(value, slot);
        if (saveBlock != nullptr) builder->SetInsertPoint(saveBlock, savePoint);
        pendingOwnedStructTemps.push_back({ slot, "string", hoistTo, nullptr });
        return true;
    }

void LLVMBackend::FlushOwnedTempsSince(const OwnedTempMark& mark, llvm::Value* keep,
                                       llvm::BasicBlock* hoistTo,
                                       bool preserveReturnedPtrTemps)
{
        llvm::Value* keepStructStorage = keep;
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(keep))
            keepStructStorage = llvm::getUnderlyingObject(load->getPointerOperand());
        auto isKeptStructTemp = [&](const PendingOwnedStructTemp& temp) {
            return temp.Alloca == keep || temp.Alloca == keepStructStorage;
        };
        // Conditional-slot arm temps of a nested join are keyed to the arm they were born in, which
        // does not dominate the outer join: re-key them (null-initialized) to `hoistTo`.
        if (hoistTo != nullptr)
            if (auto* hoistTerm = cflat_llvm::GetTerminatorOrNull(hoistTo))
                for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); ++i)
                {
                    auto& t = pendingOwnedPtrTemps[i];
                    if (t.ConditionalSlot == nullptr || t.Block == hoistTo) continue;
                    auto* slot = llvm::dyn_cast<llvm::AllocaInst>(t.ConditionalSlot);
                    if (slot == nullptr || slot->getParent() != &slot->getFunction()->getEntryBlock())
                        continue;
                    llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                    builder->SetInsertPoint(hoistTerm);
                    llvm::Type* slotTy = slot->getAllocatedType();
                    if (slotTy->isPointerTy())
                        builder->CreateStore(llvm::ConstantPointerNull::get(
                            llvm::cast<llvm::PointerType>(slotTy)), slot);
                    else  // a fat interface receiver slot
                        builder->CreateStore(llvm::ConstantAggregateZero::get(slotTy), slot);
                    t.Block = hoistTo;
                }
        // String temps registered in the branch are SSA values the join cannot name; re-home them
        // to `hoistTo` as alloca-backed struct temps so a joined value derived from one (a
        // `.data()` pointer) is not left dangling by an early free.
        if (hoistTo != nullptr)
        {
            for (size_t i = mark.Strings; i < pendingOwnedStringTemps.size(); )
            {
                auto& [value, bb] = pendingOwnedStringTemps[i];
                if (value != nullptr && value != keep && HoistOwnedStringTempTo(value, hoistTo))
                {
                    pendingOwnedStringTemps.erase(pendingOwnedStringTemps.begin() + i);
                    continue;
                }
                ++i;
            }
        }
        // Struct temps that can outlive the arm are pulled out of the range FIRST, then re-added
        // below, so neither the free loop nor the trim can retire them here.
        std::vector<PendingOwnedStructTemp> hoisted;
        if (hoistTo != nullptr)
        {
            for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); )
            {
                auto& t = pendingOwnedStructTemps[i];
                if (t.Alloca != nullptr && t.Alloca != keep && HoistOwnedStructTempTo(t, hoistTo))
                {
                    hoisted.push_back(t);
                    pendingOwnedStructTemps.erase(pendingOwnedStructTemps.begin() + i);
                    continue;
                }
                ++i;
            }
        }

        // Value-based frees first: they emit plain calls into the current block, while the
        // pointer free below opens new blocks and moves the insert point out from under them.
        {
            std::optional<llvm::DominatorTree> domTree;
            auto* curBlock = builder->GetInsertBlock();
            bool live = IsInsertBlockLive();
            for (size_t i = mark.Strings; live && i < pendingOwnedStringTemps.size(); ++i)
            {
                auto& [value, bb] = pendingOwnedStringTemps[i];
                if (value == nullptr || value == keep) continue;
                if (!OwnedTempDominatesHere(bb, curBlock, domTree)) continue;
                EmitOwnedStringTempFree(value);
            }
            for (size_t i = mark.Closures; live && i < pendingOwnedClosureTemps.size(); ++i)
            {
                auto& [value, bb] = pendingOwnedClosureTemps[i];
                if (value == nullptr || value == keep) continue;
                if (!OwnedTempDominatesHere(bb, curBlock, domTree)) continue;
                EmitOwnedClosureTempFree(value);
            }
            ReverseFullExprTemps(pendingOwnedStructTemps, mark.Structs);
            // A guarded free opens blocks, so re-read the insert block per temp.
            // A temp freed here stays consumed for the rest of the loop: this list is not trimmed
            // until after it, so a later temp's throwing dtor would otherwise pad-destroy it again.
            std::vector<llvm::Value*> freedHere;
            struct FreedHereScope
            {
                std::vector<llvm::Value*>& consumed;
                const std::vector<llvm::Value*>& added;
                ~FreedHereScope()
                {
                    for (auto* v : added)
                    {
                        auto it = std::find(consumed.rbegin(), consumed.rend(), v);
                        if (it != consumed.rend()) consumed.erase(std::next(it).base());
                    }
                }
            } freedScope{ unwindCallConsumedTemps_, freedHere };
            for (size_t i = mark.Structs; live && i < pendingOwnedStructTemps.size(); ++i)
            {
                auto& t = pendingOwnedStructTemps[i];
                if (t.Alloca == nullptr || isKeptStructTemp(t)) continue;
                if (!IsInsertBlockLive()) break;
                if (!OwnedTempDominatesHere(t.Block, builder->GetInsertBlock(), domTree)) continue;
                llvm::Value* freed = t.Alloca;
                EmitOwnedStructTempFree(t);
                if (!UnwindTempConsumedByCall(freed))
                {
                    unwindCallConsumedTemps_.push_back(freed);
                    freedHere.push_back(freed);
                }
                if (t.LiveFlag != nullptr) domTree.reset();
            }
        }
        auto pairValue   = [](const std::pair<llvm::Value*, llvm::BasicBlock*>& e) { return e.first; };
        auto ptrValue    = [](const PendingOwnedPtrTemp& e) { return e.Value; };

        // Collect the pointer temps before trimming: each free opens blocks, so the insert block
        // and dominator tree are recomputed per temp - exactly as FlushOwnedPtrTemps does.
        // A kept pointer INTO a temp (a `?:` arm `&(new T(x))->f`) outlives this range: claim it.
        ClaimOwnedPtrTempsUnder(keep, /*includeSelf*/ false, mark.Ptrs);
        ClaimIntLaunderedPtrTemps(mark.Ptrs, keep);
        // A fat interface receiver slot outlives an arm flush that hoists (a `?.` chain's result is
        // used after the arm); a non-hoisting flush frees it here, as an arm-end temp.
        auto outlivesArm = [&](const PendingOwnedPtrTemp& e) {
            if (e.ConditionalSlot == nullptr) return false;
            return hoistTo != nullptr || e.Value == nullptr || e.Value->getType() != GetFatPtrType();
        };
        std::vector<PendingOwnedPtrTemp> ptrTemps;
        for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); ++i)
        {
            if (outlivesArm(pendingOwnedPtrTemps[i])
                || pendingOwnedPtrTemps[i].Value == keep) continue;
            PendingOwnedPtrTemp temp = pendingOwnedPtrTemps[i];
            if (preserveReturnedPtrTemps && !ShouldFreeReturnedPtrTemp(temp, keep)) continue;
            ptrTemps.push_back(temp);
        }

        TrimOwnedTempsSince(pendingOwnedStringTemps,  mark.Strings,  keep, pairValue);
        TrimOwnedTempsSince(pendingOwnedClosureTemps, mark.Closures, keep, pairValue);
        size_t structWrite = mark.Structs;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
            if (isKeptStructTemp(pendingOwnedStructTemps[i]))
                pendingOwnedStructTemps[structWrite++] = pendingOwnedStructTemps[i];
        pendingOwnedStructTemps.resize(structWrite);
        size_t ptrWrite = mark.Ptrs;
        for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); ++i)
            if (outlivesArm(pendingOwnedPtrTemps[i])
                || ptrValue(pendingOwnedPtrTemps[i]) == keep)
                pendingOwnedPtrTemps[ptrWrite++] = pendingOwnedPtrTemps[i];
        pendingOwnedPtrTemps.resize(ptrWrite);

        for (auto& t : ptrTemps)
        {
            if (t.Value == nullptr || !IsInsertBlockLive()) continue;
            std::optional<llvm::DominatorTree> domTree;
            if (!OwnedTempDominatesHere(t.Block, builder->GetInsertBlock(), domTree)) continue;
            if (t.ConditionalSlot != nullptr) EmitOwnedConditionalPtrTempFree(t);
            else EmitOwnedPtrTempFree(t.Value, t.TypeName, t.AllocAlign, t.RawArrayCount, t.ReleaseGate);
        }

        // Back on the ledger, now keyed to a dominating block: the end-of-statement flush frees
        // them, and an enclosing join's own hoist can re-key them further out.
        for (auto& h : hoisted) pendingOwnedStructTemps.push_back(h);
    }

void LLVMBackend::FlushConditionalPtrTempsSince(size_t from,
                                               bool preserveReturnedPtrTemps,
                                               llvm::Value* pendingReturnValue)
{
        std::vector<PendingOwnedPtrTemp> temps;
        size_t write = from;
        for (size_t i = from; i < pendingOwnedPtrTemps.size(); ++i)
            if (pendingOwnedPtrTemps[i].ConditionalSlot != nullptr)
            {
                PendingOwnedPtrTemp temp = pendingOwnedPtrTemps[i];
                if (!preserveReturnedPtrTemps || ShouldFreeReturnedPtrTemp(temp, pendingReturnValue))
                    temps.push_back(temp);
            }
            else
                pendingOwnedPtrTemps[write++] = pendingOwnedPtrTemps[i];
        if (from < pendingOwnedPtrTemps.size()) pendingOwnedPtrTemps.resize(write);
        for (auto& t : temps)
        {
            std::optional<llvm::DominatorTree> domTree;
            if (!IsInsertBlockLive()
                || !OwnedTempDominatesHere(t.Block, builder->GetInsertBlock(), domTree)) continue;
            EmitOwnedConditionalPtrTempFree(t);
        }
    }

void LLVMBackend::RekeyOwnedTempsSince(const OwnedTempMark& mark, llvm::BasicBlock* from,
                                       llvm::BasicBlock* to)
{
        for (size_t i = mark.Strings; i < pendingOwnedStringTemps.size(); ++i)
            if (pendingOwnedStringTemps[i].second == from) pendingOwnedStringTemps[i].second = to;
        for (size_t i = mark.Closures; i < pendingOwnedClosureTemps.size(); ++i)
            if (pendingOwnedClosureTemps[i].second == from) pendingOwnedClosureTemps[i].second = to;
        for (size_t i = mark.Structs; i < pendingOwnedStructTemps.size(); ++i)
            if (pendingOwnedStructTemps[i].Block == from) pendingOwnedStructTemps[i].Block = to;
        for (size_t i = mark.Ptrs; i < pendingOwnedPtrTemps.size(); ++i)
            if (pendingOwnedPtrTemps[i].Block == from) pendingOwnedPtrTemps[i].Block = to;
    }

void LLVMBackend::DiscardOwnedTempsSince(const OwnedTempMark& mark)
{
        auto pairValue   = [](const std::pair<llvm::Value*, llvm::BasicBlock*>& e) { return e.first; };
        auto structValue = [](const PendingOwnedStructTemp& e) { return e.Alloca; };
        auto ptrValue    = [](const PendingOwnedPtrTemp& e) { return e.Value; };
        TrimOwnedTempsSince(pendingOwnedStringTemps,  mark.Strings,  nullptr, pairValue);
        TrimOwnedTempsSince(pendingOwnedClosureTemps, mark.Closures, nullptr, pairValue);
        TrimOwnedTempsSince(pendingOwnedStructTemps,  mark.Structs,  nullptr, structValue);
        TrimOwnedTempsSince(pendingOwnedPtrTemps,     mark.Ptrs,     nullptr, ptrValue);
        // Pending vectors can retain obligations from before the aborted region, so they are
        // trimmed by mark. Detection-only ledgers describe SSA values in the discarded region;
        // clear them wholesale so a later expression can never consult an aborted fact.
        ownedReturnTemps_.clear();
        ownedReturnReleaseTemps_.clear();
        ownedNewTemps_.clear();
        addrClaimedPtrTemps_.clear();
        lentJoinTemps_.clear();
        addrIntoTempValues_.clear();
        ptrToIntOfTemps_.clear();
        nullConditionalTempResults_.clear();
        cxxDefaultTernaryStorageJoins_.clear();
        rawArrayResults_.clear();
        nonLocalViewOwnershipStates_.clear();
        valueElementTypeNames_.clear();
        fatInterfaceValueTypeNames_.clear();
        viewJoinTypes_.clear();
        movedOutPtrValues_.clear();
        movedOutSourceSlots_.clear();
        movedBorrowedPtrValues_.clear();
        movedBorrowedThroughFieldValues_.clear();
        aliasReturnTempSlots_.clear();
        aliasValues_.clear();
        aliasTransferResults_.clear();
        tempFieldValues_.clear();
        tempSubscriptValues_.clear();
    }

LLVMBackend::DetectionLedgerSnapshot LLVMBackend::SnapshotDetectionLedgers() const
{
        DetectionLedgerSnapshot snapshot;
        snapshot.ownedReturnTemps_ = ownedReturnTemps_;
        snapshot.ownedReturnReleaseTemps_ = ownedReturnReleaseTemps_;
        snapshot.ownedNewTemps_ = ownedNewTemps_;
        snapshot.addrClaimedPtrTemps_ = addrClaimedPtrTemps_;
        snapshot.lentJoinTemps_ = lentJoinTemps_;
        snapshot.addrIntoTempValues_ = addrIntoTempValues_;
        snapshot.ptrToIntOfTemps_ = ptrToIntOfTemps_;
        snapshot.nullConditionalTempResults_ = nullConditionalTempResults_;
        snapshot.rawArrayResults_ = rawArrayResults_;
        snapshot.nonLocalViewOwnershipStates_ = nonLocalViewOwnershipStates_;
        snapshot.valueElementTypeNames_ = valueElementTypeNames_;
        snapshot.fatInterfaceValueTypeNames_ = fatInterfaceValueTypeNames_;
        snapshot.viewJoinTypes_ = viewJoinTypes_;
        snapshot.movedOutPtrValues_ = movedOutPtrValues_;
        snapshot.movedOutSourceSlots_ = movedOutSourceSlots_;
        snapshot.movedBorrowedPtrValues_ = movedBorrowedPtrValues_;
        snapshot.movedBorrowedThroughFieldValues_ = movedBorrowedThroughFieldValues_;
        snapshot.aliasValues_ = aliasValues_;
        snapshot.aliasTransferResults_ = aliasTransferResults_;
        snapshot.aliasReturnTempSlots_ = aliasReturnTempSlots_;
        snapshot.tempFieldValues_ = tempFieldValues_;
        snapshot.tempSubscriptValues_ = tempSubscriptValues_;
        return snapshot;
}

void LLVMBackend::RestoreDetectionLedgers(DetectionLedgerSnapshot snapshot)
{
        ownedReturnTemps_ = std::move(snapshot.ownedReturnTemps_);
        ownedReturnReleaseTemps_ = std::move(snapshot.ownedReturnReleaseTemps_);
        ownedNewTemps_ = std::move(snapshot.ownedNewTemps_);
        addrClaimedPtrTemps_ = std::move(snapshot.addrClaimedPtrTemps_);
        lentJoinTemps_ = std::move(snapshot.lentJoinTemps_);
        addrIntoTempValues_ = std::move(snapshot.addrIntoTempValues_);
        ptrToIntOfTemps_ = std::move(snapshot.ptrToIntOfTemps_);
        nullConditionalTempResults_ = std::move(snapshot.nullConditionalTempResults_);
        rawArrayResults_ = std::move(snapshot.rawArrayResults_);
        nonLocalViewOwnershipStates_ = std::move(snapshot.nonLocalViewOwnershipStates_);
        valueElementTypeNames_ = std::move(snapshot.valueElementTypeNames_);
        fatInterfaceValueTypeNames_ = std::move(snapshot.fatInterfaceValueTypeNames_);
        viewJoinTypes_ = std::move(snapshot.viewJoinTypes_);
        movedOutPtrValues_ = std::move(snapshot.movedOutPtrValues_);
        movedOutSourceSlots_ = std::move(snapshot.movedOutSourceSlots_);
        movedBorrowedPtrValues_ = std::move(snapshot.movedBorrowedPtrValues_);
        movedBorrowedThroughFieldValues_ = std::move(snapshot.movedBorrowedThroughFieldValues_);
        aliasValues_ = std::move(snapshot.aliasValues_);
        aliasTransferResults_ = std::move(snapshot.aliasTransferResults_);
        aliasReturnTempSlots_ = std::move(snapshot.aliasReturnTempSlots_);
        tempFieldValues_ = std::move(snapshot.tempFieldValues_);
        tempSubscriptValues_ = std::move(snapshot.tempSubscriptValues_);
}

void LLVMBackend::FlushOwnedTemps()
{
        NoteNativeCtorResultRelocations();
        FlushOwnedStringTemps();
        FlushOwnedClosureTemps();
        FlushOwnedStructTemps();
        // Last: freeing a pointer temp opens blocks, which would move the insert point out from
        // under the value-based flushes above.
        FlushOwnedPtrTemps();
        // Detection-only ledgers: end of a full expression retires its owning results.
        ownedReturnTemps_.clear();
        ownedReturnReleaseTemps_.clear();
        ownedNewTemps_.clear();
        addrClaimedPtrTemps_.clear();
        lentJoinTemps_.clear();
        addrIntoTempValues_.clear();
        ptrToIntOfTemps_.clear();
        nullConditionalTempResults_.clear();
        cxxDefaultTernaryStorageJoins_.clear();
        rawArrayResults_.clear();
        valueElementTypeNames_.clear();
        fatInterfaceValueTypeNames_.clear();
        viewJoinTypes_.clear();
        // A named function is one shared llvm::Function constant, so a cast's launder must not
        // outlive its statement (see codeValueDataCasts_). codeValues_ deliberately survives.
        codeValueDataCasts_.clear();
        // Reset the ambient occurrence for the next statement (see currentCastOccurrence_'s
        // comment) - a call-argument's bumped id must never survive past its own statement.
        currentCastOccurrence_ = 0;
        aliasReturnTempSlots_.clear();
        // Same boundary destructs the owning temp, so its unique-field reads retire with it.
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
        movedBorrowedThroughFieldValues_.clear();
        nonOwningStructJoins_.clear();
        uniqueFieldReadValues_.clear();
        uniqueFieldReadJoins_.clear();
        aliasValues_.clear();
        aliasTransferResults_.clear();
        tempFieldValues_.clear();
        tempSubscriptValues_.clear();
    }

bool LLVMBackend::NeedsConditionalDropFlag(const NamedVariable& namedVar) const
{
        if (namedVar.RarePtrs.get().ConditionalDropFlag != nullptr || namedVar.Storage == nullptr || builder == nullptr)
            return namedVar.RarePtrs.get().ConditionalDropFlag != nullptr;
        const std::string& typeName = namedVar.TypeAndValue.TypeName;
        if (!(IsForeignNontrivialCxxClass(typeName) || HasForeignNontrivialCxxField(typeName)))
            return false;
        auto* moveBlock = builder->GetInsertBlock();
        if (moveBlock == nullptr) return false;
        if (namedVar.DeclarationScopeDepth < stackNamedVariable.size()) return true;
        if (IsInsideOwnershipControlFrame(OwnFlagLoopFrame)
            && namedVar.DeclarationBlock != moveBlock)
            return true;
        if (namedVar.DeclarationBlock == nullptr || moveBlock == namedVar.DeclarationBlock)
            return false;

        // A direct successor of a conditional/switch terminator is a branch arm. A join block
        // has multiple predecessors, so a move after the branch remains straight-line cleanup.
        if (llvm::pred_size(moveBlock) != 1) return false;
        auto* predecessor = *llvm::pred_begin(moveBlock);
        auto* terminator = predecessor->getTerminatorOrNull();
        return terminator != nullptr && terminator->getNumSuccessors() > 1;
    }

llvm::GlobalVariable* LLVMBackend::EnsureGlobalCxxLiveFlag(const NamedVariable& namedVar)
{
        auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(namedVar.Storage);
        if (global == nullptr || !IsForeignNontrivialCxxClass(namedVar.TypeAndValue.TypeName))
            return nullptr;
        const std::string key = global->getName().str();
        if (auto it = globalCxxLiveFlags_.find(key); it != globalCxxLiveFlags_.end())
            return it->second;

        const std::string flagName = "__cflat_cxx_live." + key;
        auto* flag = module->getGlobalVariable(flagName, true);
        if (flag == nullptr)
        {
            flag = new llvm::GlobalVariable(
                *module, builder->getInt1Ty(), false, global->getLinkage(),
                llvm::ConstantInt::getTrue(*context), flagName);
        }
        globalCxxLiveFlags_[key] = flag;
        return flag;
    }

void LLVMBackend::EnsureLoopConditionalDropFlag(NamedVariable& namedVar, bool initiallyLive)
{
        if (!IsInsideOwnershipControlFrame(OwnFlagLoopFrame) || namedVar.IsStaticLocal
            || namedVar.IsRangeForBorrow || namedVar.AddressEscaped)
            return;
        EnsureConditionalDropFlag(namedVar, initiallyLive);
    }

void LLVMBackend::EnsureConditionalDropFlag(NamedVariable& namedVar, bool initiallyLive)
{
        if (namedVar.RarePtrs.get().ConditionalDropFlag != nullptr || !NeedsConditionalDropFlag(namedVar)) return;
        auto* savedBlock = builder->GetInsertBlock();
        auto savedPoint = builder->GetInsertPoint();
        namedVar.RarePtrs.mut().ConditionalDropFlag = AllocaAtEntry(
            builder->getInt1Ty(), nullptr, namedVar.TypeAndValue.VariableName + ".dropflag");

        auto* declarationBlock = namedVar.DeclarationBlock;
        if (auto* terminator = declarationBlock != nullptr && declarationBlock != savedBlock
                ? cflat_llvm::GetTerminatorOrNull(declarationBlock) : nullptr)
        {
            builder->SetInsertPoint(declarationBlock, terminator->getIterator());
        }
        else if (declarationBlock != nullptr && declarationBlock != savedBlock)
        {
            builder->SetInsertPoint(declarationBlock);
        }
        // A nested compound can share its LLVM block with the declaration. In that case the
        // first move is the first point at which the lazily-created flag can be initialized.
        builder->CreateStore(builder->getInt1(initiallyLive), namedVar.RarePtrs.get().ConditionalDropFlag);
        if (savedBlock != nullptr) builder->SetInsertPoint(savedBlock, savedPoint);
    }

void LLVMBackend::RearmConditionalDropFlag(NamedVariable& namedVar)
{
        if (namedVar.RarePtrs.get().ConditionalDropFlag == nullptr || builder == nullptr) return;
        builder->CreateStore(builder->getInt1(true), namedVar.RarePtrs.get().ConditionalDropFlag);
    }

void LLVMBackend::EmitConditionalFullDestructor(const NamedVariable& namedVar, llvm::Function* dtor)
{
        if (dtor == nullptr) return;
        const bool scopeExit = std::exchange(markScopeRelease_, false);
        auto emitDestructor = [&]() {
            EmitFullDestructorOverStorage(*builder, namedVar.Storage, namedVar.BaseType, dtor,
                                          namedVar.TypeAndValue.TypeName, true);
            if (scopeExit && !builder->GetInsertBlock()->empty())
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&builder->GetInsertBlock()->back()))
                    call->setMetadata(kScopeReleaseMetadata, llvm::MDNode::get(*context, {}));
        };
        if (namedVar.RarePtrs.get().ConditionalDropFlag == nullptr)
        {
            emitDestructor();
            return;
        }
        auto* function = builder->GetInsertBlock()->getParent();
        auto* liveBlock = llvm::BasicBlock::Create(*context, "cxx.drop.live", function);
        auto* afterBlock = llvm::BasicBlock::Create(*context, "cxx.drop.after", function);
        auto* live = builder->CreateLoad(builder->getInt1Ty(), namedVar.RarePtrs.get().ConditionalDropFlag,
                                         "cxx.drop.livef");
        builder->CreateCondBr(live, liveBlock, afterBlock);
        builder->SetInsertPoint(liveBlock);
        emitDestructor();
        builder->CreateBr(afterBlock);
        builder->SetInsertPoint(afterBlock);
    }

// The ~unique<T> of a scope exit is marked, to tell it from the one an assignment runs.
void LLVMBackend::DropLocalAtScopeExit(const NamedVariable& namedVar)
{
        markScopeRelease_ = !namedVar.TypeAndValue.Pointer && IsCoreUniqueType(namedVar.TypeAndValue.TypeName);
        DropValue(namedVar);
        markScopeRelease_ = false;
    }

void LLVMBackend::DropValue(const NamedVariable& namedVar)
{
        // A `static` local's storage outlives the scope (and every later call), so scope exit must
        // not destruct it. Policy: a static local is destructed NEVER - no atexit machinery.
        if (namedVar.IsStaticLocal) return;
        if (namedVar.IsRangeForBorrow) return;
        // A plain pointer parameter can be represented by a raw pointer slot even when its
        // TypeAndValue pointer bit was stripped by an lvalue walk. It borrows the pointee and
        // must never fall through to a value destructor.
        if (!IsOwnedAtScopeExit(namedVar) && namedVar.BaseType != nullptr && namedVar.BaseType->isPointerTy()) return;
        // An owning interface local owns a heap-boxed object: free it via the vtable dtor slot
        // + operator delete (mirrors the owning-pointer path; data field nulled so a prior delete no-ops).
        if (IsOwningUniqueArray(namedVar))
        {
            EmitOwningUniqueArrayCleanup(namedVar);
            return;
        }
        if (IsOwningInterfaceValue(namedVar))
        {
            EmitOwningInterfaceCleanup(namedVar);
            return;
        }
        if (namedVar.TypeAndValue.Pointer && IsOwnedAtScopeExit(namedVar))
        {
            markScopeRelease_ = true;
            if (namedVar.RarePtrs.get().RefCountStorage == nullptr)
            {
                EmitOwningPtrCleanup(namedVar);
            }
            else
            {
                auto* cur = builder->CreateLoad(builder->getInt32Ty(), namedVar.RarePtrs.get().RefCountStorage);
                auto* dec = builder->CreateSub(cur, builder->getInt32(1), "refdec");
                builder->CreateStore(dec, namedVar.RarePtrs.get().RefCountStorage);
                // The count is now the ownership authority. A field escape may have cleared the
                // local's OwnFlag, but the final reference still has to destroy the allocation.
                NamedVariable lastReference = namedVar;
                lastReference.OwnFlagActive = false;
                EmitConditionalOwningPtrCleanup(lastReference, dec);
            }
            return;
        }
        if (namedVar.TypeAndValue.Pointer) return;
        auto it = dataStructures.find(namedVar.TypeAndValue.TypeName);
        if (it != dataStructures.end())
        {
            // String dtor is emitted unconditionally - the runtime OWNED bit (_len high bit) decides.
            // Legacy IsOwningString skipped genuinely-owned strings the compiler couldn't prove owned, leaking their buffer.
            if (namedVar.TypeAndValue.TypeName == "string")
            {
                if (namedVar.BorrowsOwnedString || namedVar.IsAliasBorrow) return;
                EnsureStringDtorRegistered();
                if (it->second.Destructor == nullptr) return;
                EmitFullDestructorOverStorage(*builder, namedVar.Storage, namedVar.BaseType,
                                              it->second.Destructor, "string", true);
                return;
            }
            // Non-string struct local: run the full destructor (user dtor + members).
            // Skip an `alias`-bound local - it borrows storage it does not own (double-free).
            if (namedVar.IsAliasBorrow && namedVar.RarePtrs.get().ConditionalDropFlag == nullptr) return;
            // unique<T>'s destructor is null-safe after a move; keep it for a sibling left live
            // on another branch even when merged moved-state marks this source as maybe moved.
            if (namedVar.IsMoved && HasTypeAnnotation(namedVar.TypeAndValue.TypeName, "unique")
                && !IsCoreUniqueType(namedVar.TypeAndValue.TypeName)) return;
            // A foreign nontrivial C++ local released explicitly (`_ = move x;`) already ran its
            // C++ destructor and had its storage zeroed - running it again is a double destruction.
            // A plain `move x` (into another slot or a by-value parameter) does NOT set this flag:
            // per the M4b ruling the moved-from object is still destroyed at scope exit.
            if (namedVar.ExplicitlyMovedNull
                && (IsForeignNontrivialCxxClass(namedVar.TypeAndValue.TypeName)
                    || HasForeignNontrivialCxxField(namedVar.TypeAndValue.TypeName))
                && namedVar.RarePtrs.get().ConditionalDropFlag == nullptr) return;
            if (namedVar.Storage == returnedStructDtorShellAlloca)
            {
                EmitConditionalFullDestructor(namedVar, returnedStructDtorShellFunction);
                return;
            }
            // Skip the struct value being moved out via `return` - the caller now owns it.
            if (namedVar.Storage == returnedStructDtorSkipAlloca) return;
            // A fixed-array local (`T[N] a;`) owns every element - destruct all N.
            if (auto* fn = GetOrCreateFullDestructor(namedVar.TypeAndValue.TypeName))
                EmitConditionalFullDestructor(namedVar, fn);
            DropNonLocalViewFields(namedVar);
        }
    }

/*
 * True only where DropValue returns before emitting anything: its leading early returns, read
 * in the same order. A non-pointer miss in dataStructures counts only for a non-aggregate
 * BaseType, so a struct registered later (mid cleanup chain) cannot turn the answer stale.
 * Keep in step with DropValue.
 */
bool LLVMBackend::DropValueEmitsNothing(const NamedVariable& namedVar) const
{
        if (namedVar.IsStaticLocal || namedVar.IsRangeForBorrow) return true;
        if (!IsOwnedAtScopeExit(namedVar) && namedVar.BaseType != nullptr && namedVar.BaseType->isPointerTy()) return true;
        if (IsOwningUniqueArray(namedVar) || IsOwningInterfaceValue(namedVar)) return false;
        if (namedVar.TypeAndValue.Pointer) return !IsOwnedAtScopeExit(namedVar);
        return namedVar.BaseType != nullptr && !namedVar.BaseType->isAggregateType()
            && dataStructures.find(namedVar.TypeAndValue.TypeName) == dataStructures.end();
    }

bool LLVMBackend::OwnsDroppableResource(const NamedVariable& namedVar) const
{
        if (namedVar.IsStaticLocal) return false;   // never dropped; see DropValue
        if (namedVar.IsRangeForBorrow) return false;
        if (!IsOwnedAtScopeExit(namedVar) && namedVar.BaseType != nullptr && namedVar.BaseType->isPointerTy()) return false;
        if (IsOwningUniqueArray(namedVar)) return true;
        if (IsOwningInterfaceValue(namedVar)) return true;
        if (namedVar.TypeAndValue.Pointer && IsOwnedAtScopeExit(namedVar)) return true;
        if (namedVar.TypeAndValue.Pointer) return false;
        auto it = dataStructures.find(namedVar.TypeAndValue.TypeName);
        if (it == dataStructures.end()) return false;
        if (namedVar.TypeAndValue.TypeName == "string")
            return !(namedVar.BorrowsOwnedString || namedVar.IsAliasBorrow);
        if (namedVar.IsAliasBorrow && namedVar.RarePtrs.get().ConditionalDropFlag == nullptr) return false;
        if (namedVar.Storage == returnedStructDtorSkipAlloca) return false;
        if (namedVar.ExplicitlyMovedNull
            && (IsForeignNontrivialCxxClass(namedVar.TypeAndValue.TypeName)
                || HasForeignNontrivialCxxField(namedVar.TypeAndValue.TypeName))
            && namedVar.RarePtrs.get().ConditionalDropFlag == nullptr) return false;
        return true;
    }

void LLVMBackend::EmitDestructorsForScope(const StackState& frame)
{
        if (!IsInsertBlockLive())
            return;

        // Cleanup destructors have no user location. Pin a synthetic location to the function
        // line to avoid the -g verifier rejecting untagged inlinable calls after a branch/return.
        if (currentSubprogram && !builder->getCurrentDebugLocation())
        {
            builder->SetCurrentDebugLocation(llvm::DILocation::get(
                *context, currentSubprogram->getLine(), 0, currentSubprogram));
        }

        std::vector<const NamedVariable*> locals;
        locals.reserve(frame.namedVariable.size());
        for (const auto& entry : frame.namedVariable)
            locals.push_back(&entry.second);
        std::ranges::sort(locals, [](const auto* left, const auto* right) {
            return left->DeclSequence > right->DeclSequence;
        });
        for (const auto* namedVar : locals)
            if (namedVar->DeclSequence < unwindSkipSeqFloor_)
                DropLocalAtScopeExit(*namedVar);

        EmitScopeArgumentAndLockCleanups(frame);
    }

void LLVMBackend::EmitScopeArgumentAndLockCleanups(const StackState& frame)
{
        if (frame.heldTemps) EmitScopeHeldTemps(*frame.heldTemps);
        // Clean up owning function parameters (move params)
        for (const auto& [varName, namedVar] : frame.functionArgument)
        {
            // Any interface fat-ptr param is handled here, never falling through to EmitOwningPtrCleanup
            // (which would bitcast the {i8*,i8*} slot - invalid IR); only a `unique` (owning) one is freed.
            if (namedVar.TypeAndValue.IsFatInterfaceValue())
            {
                if (IsOwningInterfaceValue(namedVar))
                    EmitOwningInterfaceCleanup(namedVar);
                continue;
            }
            if (IsOwnedAtScopeExit(namedVar) && namedVar.Storage != nullptr)
                EmitOwningPtrCleanup(namedVar);

            // Clean up move string parameters (move string param - non-pointer ownership)
            if (namedVar.IsOwningString && namedVar.Storage != nullptr)
            {
                EnsureStringDtorRegistered();
                auto it = dataStructures.find("string");
                if (it != dataStructures.end() && it->second.Destructor != nullptr)
                    builder->CreateCall(it->second.Destructor->getFunctionType(), it->second.Destructor, { namedVar.Storage });
            }

            // Clean up move struct parameters
            if (namedVar.IsOwningStruct && namedVar.Storage != nullptr)
            {
                // A foreign C++ move parameter aliases the caller's moved-from object. The
                // caller owns its lifetime, so a move-constructing container store suppresses
                // this callee-side cleanup while leaving the caller's destructor intact.
                if (namedVar.ExplicitlyMovedNull
                    && (IsForeignNontrivialCxxClass(namedVar.TypeAndValue.TypeName)
                        || HasForeignNontrivialCxxField(namedVar.TypeAndValue.TypeName)))
                    continue;
                if (namedVar.IsMoved && HasTypeAnnotation(namedVar.TypeAndValue.TypeName, "unique")
                    && !IsCoreUniqueType(namedVar.TypeAndValue.TypeName))
                    continue;
                if (namedVar.Storage == returnedStructDtorShellAlloca)
                    EmitConditionalFullDestructor(namedVar, returnedStructDtorShellFunction);
                else if (namedVar.Storage == returnedStructDtorSkipAlloca)
                    continue;
                else if (auto* dtor = GetOrCreateFullDestructor(namedVar.TypeAndValue.TypeName))
                    builder->CreateCall(dtor->getFunctionType(), dtor, { namedVar.Storage });
            }
        }

        // Release locks held by this scope (lock statement). Acquired in argument
        // order, so release in reverse to respect nested lock ordering.
        for (auto it = frame.lockCleanups.rbegin(); it != frame.lockCleanups.rend(); ++it)
        {
            builder->CreateCall(it->UnlockFn->getFunctionType(), it->UnlockFn, { it->MutexPtr });
        }
    }

bool LLVMBackend::CalleeMayUnwind(const FunctionSymbol& symbol) const
{
        if (!cppInteropUsed_) return false;
        if (symbol.IsCxx) return !symbol.IsNoexcept;
        if (symbol.IsCInteropDeclaration) return false;
        if (symbol.CannotUnwind
            && std::none_of(symbol.NoUnwindExternDeps.begin(), symbol.NoUnwindExternDeps.end(),
                            [&](const std::string& n) { return cflatExternBodyNames_.count(n) != 0; }))
            return false;
        llvm::Function* fn = symbol.Function;
        if (fn == nullptr) return true;
        if (fn->isIntrinsic() || fn->doesNotThrow()) return false;
        // A body-less `extern` prototype names a C function (malloc, printf); a CFlat
        // function body can reach a throwing C++ callee transitively.
        return !(symbol.External && fn->isDeclaration() && !symbol.HasCFlatBody);
}

/*
 * Proves a complete core body cannot unwind: every call is direct and reaches an intrinsic, a
 * nounwind function, a C prototype without function-pointer parameters, or a core body proven
 * the same way. An indirect call, an invoke, inline asm, a C++ callee, a function whose address
 * escapes as a value (a callback) and any recursion (a cycle is never proven) all refuse.
 */
size_t LLVMBackend::InferCoreNoUnwind()
{
        std::unordered_map<const llvm::Function*, std::vector<FunctionSymbol*>> symbolsOf;
        for (auto& [key, syms] : functionTable)
            for (auto& sym : syms)
                if (sym.Function != nullptr) symbolsOf[sym.Function].push_back(&sym);

        enum class State { Visiting, Proven, Refused };
        std::unordered_map<const llvm::Function*, State> state;
        std::unordered_map<const llvm::Function*, std::set<std::string>> deps;
        std::function<bool(const llvm::Function*)> prove = [&](const llvm::Function* f) -> bool {
            if (f->isIntrinsic() || f->doesNotThrow()) return true;
            if (auto it = state.find(f); it != state.end()) return it->second == State::Proven;
            // A synthesized helper (destructor, implicit ctor) has no symbol; its body decides.
            auto symIt = symbolsOf.find(f);
            if (symIt == symbolsOf.end() && f->isDeclaration()) return false;
            if (symIt != symbolsOf.end())
                for (const FunctionSymbol* sym : symIt->second)
                    if (sym->IsCxx || !sym->IsNoexcept) return false;
            if (f->isDeclaration())
            {
                // A body-less C prototype; a function-pointer parameter may call back into CFlat.
                for (const FunctionSymbol* sym : symIt->second)
                {
                    if (!sym->External || sym->HasCFlatBody) return false;
                    for (const auto& p : sym->Parameters)
                        if (p.IsFunctionPointer) return false;
                }
                deps[f] = { f->getName().str() };
                return true;
            }
            state[f] = State::Visiting;
            bool ok = true;
            for (const auto& bb : *f)
            {
                for (const auto& inst : bb)
                {
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                    if (call != nullptr)
                    {
                        const llvm::Function* callee = call->getCalledFunction();
                        if (llvm::isa<llvm::InvokeInst>(call) || call->isInlineAsm()
                            || callee == nullptr || !prove(callee))
                            ok = false;
                        else if (auto d = deps.find(callee); d != deps.end())
                        {
                            const std::set<std::string> calleeDeps = d->second;
                            deps[f].insert(calleeDeps.begin(), calleeDeps.end());
                        }
                    }
                    for (const auto& op : inst.operands())
                    {
                        if (call != nullptr && &op == &call->getCalledOperandUse()) continue;
                        if (llvm::isa<llvm::Function>(op.get()->stripPointerCasts())) ok = false;
                    }
                    if (!ok) break;
                }
                if (!ok) break;
            }
            state[f] = ok ? State::Proven : State::Refused;
            return ok;
        };

        size_t marked = 0;
        // Order-free: a callee still Visiting means a cycle, refused from any entry point, so the
        // proven set and its deps do not depend on which function the walk starts from.
        for (auto& [fn, syms] : symbolsOf)
        {
            if (fn->isDeclaration() || !prove(fn)) continue;
            const auto d = deps.find(fn);
            for (FunctionSymbol* sym : syms)
            {
                sym->CannotUnwind = true;
                if (d != deps.end())
                    sym->NoUnwindExternDeps.assign(d->second.begin(), d->second.end());
            }
            ++marked;
        }
        return marked;
}

void LLVMBackend::NoteCFlatExternBody(const std::string& functionName, const std::string& linkageName)
{
        cflatExternBodyNames_.insert(linkageName);
        auto it = functionTable.find(functionName);
        if (it == functionTable.end()) return;
        for (auto& sym : it->second)
            if (sym.External && !sym.IsCxx && !sym.IsCInteropDeclaration && sym.Function != nullptr
                && sym.Function->getName() == linkageName)
            {
                sym.HasCFlatBody = true;
                // Param ext attributes belong to declarations of C functions only: a CFlat
                // caller through function<> may not extend, and a signext param would trust
                // garbage. The RETURN attribute stays: the definition itself extends, so a C
                // caller may trust it and a function<> caller (no call-site attr) is unaffected.
                llvm::Function* fn = sym.Function;
                for (unsigned i = 0; i < fn->arg_size(); ++i)
                {
                    fn->removeParamAttr(i, llvm::Attribute::SExt);
                    fn->removeParamAttr(i, llvm::Attribute::ZExt);
                }
            }
}

uint64_t LLVMBackend::UnwindInitFloorForDepth(size_t depth) const
{
        for (auto it = unwindInitFloors_.rbegin(); it != unwindInitFloors_.rend(); ++it)
            if (it->first == depth) return it->second;
        return UINT64_MAX;
}

bool LLVMBackend::UnwindTempConsumedByCall(llvm::Value* v) const
{
        return v != nullptr && std::find(unwindCallConsumedTemps_.begin(),
                                         unwindCallConsumedTemps_.end(), v)
                                   != unwindCallConsumedTemps_.end();
}

void LLVMBackend::NoteUnwindPartial(UnwindPartialEntry::Kind kind, llvm::Value* v,
                                    const std::string& typeName, uint64_t allocAlign,
                                    llvm::Value* count)
{
        if (!cppInteropUsed_ || v == nullptr || builder->GetInsertBlock() == nullptr) return;
        // Only what the pad would actually release: otherwise the entry just turns later calls
        // into invokes with an empty pad.
        // A finished fixed-array field value is destroyed element by element.
        if (kind == UnwindPartialEntry::Kind::Value
            && ((!v->getType()->isStructTy() && !v->getType()->isArrayTy())
                || !HasNonTrivialDestructor(typeName)))
            return;
        if (kind == UnwindPartialEntry::Kind::Members
            && GetOrCreateFullDestructor(typeName, /*membersOnly=*/true) == nullptr)
            return;
        if (kind == UnwindPartialEntry::Kind::Slot && !HasNonTrivialDestructor(typeName)) return;
        unwindPartial_.push_back({ kind, v, typeName, builder->GetInsertBlock()->getParent(),
                                   allocAlign, count });
}

void LLVMBackend::NoteUnwindOwnedPointer(llvm::Value* v, const std::string& typeName,
                                         uint64_t allocAlign, bool owned)
{
        if (!cppInteropUsed_ || v == nullptr || builder->GetInsertBlock() == nullptr) return;
        for (const auto& t : pendingOwnedPtrTemps)
            if (t.Value == v) return;
        std::string pointee = typeName;
        if (const OwnedReturnReleaseTemp* e = FindOwnedReturnEntry(v);
            e != nullptr && (e->IsOwningPtr || e->IsOwningInterface))
        {
            pointee = e->TypeName;
            allocAlign = e->AllocAlign;
        }
        else if (const OwnedNewTemp* n = FindOwnedNewTemp(v); n != nullptr && !n->TypeName.empty())
        {
            pointee = n->TypeName;
            allocAlign = n->AllocAlign;
        }
        else if (!owned || !v->getType()->isPointerTy()) return;
        unwindPartial_.push_back({ UnwindPartialEntry::Kind::OwnedPtr, v, ResolveTypeAlias(pointee),
                                   builder->GetInsertBlock()->getParent(), allocAlign, RawArrayCountOf(v) });
}

void LLVMBackend::EmitUnwindPartialRelease(const UnwindPartialEntry& e)
{
        switch (e.K)
        {
        case UnwindPartialEntry::Kind::OwnedPtr:
        {
            // A class 'operator delete' releases its own single object, as `delete` does.
            if (e.Count != nullptr || !e.V->getType()->isPointerTy()
                || !HasCflatClassAllocFunction(e.TypeName, "operator delete"))
            {
                EmitOwnedPtrTempFree(e.V, e.TypeName, e.AllocAlign, e.Count);
                return;
            }
            auto* fn = builder->GetInsertBlock()->getParent();
            auto* freeBB = llvm::BasicBlock::Create(*context, "unwind.del", fn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "unwind.deldone", fn);
            builder->CreateCondBr(builder->CreateIsNull(e.V), doneBB, freeBB);
            builder->SetInsertPoint(freeBB);
            NamedVariable owner;
            EmitOwningPtrDestructor(owner, e.V, e.TypeName, nullptr);
            llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = e.TypeName });
            EmitUserNewHeapFree(e.TypeName, e.V, objectType != nullptr && objectType->isSized()
                ? builder->getInt64(module->getDataLayout().getTypeAllocSize(objectType)) : nullptr);
            builder->CreateBr(doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        case UnwindPartialEntry::Kind::Value:
        {
            llvm::Function* dtor = GetOrCreateFullDestructor(e.TypeName);
            if (dtor == nullptr) return;
            // The field's finished value is an SSA aggregate; destroy it through a spill.
            auto* tmp = AllocaAtEntry(e.V->getType(), nullptr, "unwind.part");
            builder->CreateStore(e.V, tmp);
            if (e.V->getType()->isArrayTy())
            {
                llvm::Type* elemTy = nullptr;
                const uint64_t n = PeelFixedArrayType(e.V->getType(), elemTy);
                EmitUnwindPartialRelease({ UnwindPartialEntry::Kind::ArrayPrefix, tmp, e.TypeName,
                                           e.Fn, 0, builder->getInt64(n), elemTy });
                return;
            }
            builder->CreateCall(dtor->getFunctionType(), dtor, { tmp });
            return;
        }
        case UnwindPartialEntry::Kind::ArrayPrefix:
        {
            llvm::Function* dtor = GetOrCreateFullDestructor(e.TypeName);
            if (dtor == nullptr || e.Count == nullptr || e.ElemTy == nullptr) return;
            auto destroyAt = [&](llvm::Value* index) {
                builder->CreateCall(dtor->getFunctionType(), dtor,
                    { builder->CreateInBoundsGEP(e.ElemTy, e.V, { index }, "unwind.arrelem") });
            };
            auto* constCount = llvm::dyn_cast<llvm::ConstantInt>(e.Count);
            if (constCount != nullptr && constCount->getZExtValue() <= kMaxUnrolledArrayElements)
            {
                for (uint64_t i = constCount->getZExtValue(); i > 0; --i)
                    destroyAt(builder->getInt64(i - 1));
                return;
            }
            // Newest first: i = count-1 down to 0.
            auto* i64Ty = builder->getInt64Ty();
            llvm::Value* total = builder->CreateZExtOrTrunc(e.Count, i64Ty, "unwind.arrn");
            auto* fn = builder->GetInsertBlock()->getParent();
            auto* preBB = builder->GetInsertBlock();
            auto* loopBB = llvm::BasicBlock::Create(*context, "unwind.arrloop", fn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "unwind.arrdone", fn);
            builder->CreateCondBr(builder->CreateICmpNE(total, builder->getInt64(0)), loopBB, doneBB);
            builder->SetInsertPoint(loopBB);
            auto* idx = builder->CreatePHI(i64Ty, 2, "unwind.arri");
            idx->addIncoming(total, preBB);
            auto* prev = builder->CreateSub(idx, builder->getInt64(1), "unwind.arrprev");
            destroyAt(prev);
            idx->addIncoming(prev, builder->GetInsertBlock());
            builder->CreateCondBr(builder->CreateICmpNE(prev, builder->getInt64(0)), loopBB, doneBB);
            builder->SetInsertPoint(doneBB);
            return;
        }
        case UnwindPartialEntry::Kind::Slot:
            if (llvm::Function* dtor = GetOrCreateFullDestructor(e.TypeName))
                builder->CreateCall(dtor->getFunctionType(), dtor, { e.V });
            return;
        case UnwindPartialEntry::Kind::Members:
            if (llvm::Function* dtor = GetOrCreateFullDestructor(e.TypeName, /*membersOnly=*/true))
                builder->CreateCall(dtor->getFunctionType(), dtor, { e.V });
            return;
        case UnwindPartialEntry::Kind::StaticFlag:
            // The initializer threw: the object was never completed, so the next entry retries.
            builder->CreateStore(builder->getInt8(0), e.V);
            return;
        case UnwindPartialEntry::Kind::CxxHeap:
            EmitCxxHeapFree(e.TypeName, e.V);
            return;
        case UnwindPartialEntry::Kind::CxxHeapArray:
            EmitCxxHeapFreeArray(e.TypeName, e.V, e.Count, e.AllocAlign);
            return;
        case UnwindPartialEntry::Kind::CflatHeap:
        case UnwindPartialEntry::Kind::UserNewHeap:
        {
            // A user 'T.operator new' block goes to T's usual deallocator (or none when T declares
            // only non-usual ones); with no class operator delete it falls to the global free below.
            if (e.K == UnwindPartialEntry::Kind::UserNewHeap && EmitUserNewHeapFree(e.TypeName, e.V, e.Count))
                return;
            // Free only: the constructor never returned, so there is no object to destroy.
            uint64_t effAlign = e.AllocAlign;
            TypeAndValue tv{ .TypeName = e.TypeName };
            if (llvm::Type* t = GetType(tv); t != nullptr && t->isSized())
                effAlign = std::max(effAlign, GetEffectiveAlignmentForType(e.TypeName, t));
            llvm::Function* del = effAlign > kDefaultNewAlign
                ? GetFunction("__delete_aligned") : GetFunction("operator delete");
            if (del != nullptr)
                builder->CreateCall(del->getFunctionType(), del,
                    { builder->CreateBitCast(e.V, cflat_llvm::PointerTo(builder->getInt8Ty())) });
            return;
        }
        }
}

/*
 * Release a block from a user 'T.operator new' whose construction never finished, choosing the
 * deallocator like clang ([basic.stc.dynamic.deallocation] usual deallocation function): T's
 * one-arg (void*) operator delete, else the sized (void*, 64-bit integer) one passed allocSize.
 * T declaring only non-usual deletes ((void*, int), (void*, void*), ...) frees nothing, as clang.
 * Returns false when T declares no operator delete (the caller frees globally). Selection is by
 * signature only - never a user-facing overload error from an unwind pad.
 */
bool LLVMBackend::EmitUserNewHeapFree(const std::string& typeName, llvm::Value* ptr, llvm::Value* allocSize)
{
        auto it = functionTable.find(typeName + ".operator delete");
        if (it == functionTable.end() || it->second.empty()) return false;
        const FunctionSymbol* oneArg = nullptr;
        const FunctionSymbol* sized = nullptr;
        // A CFlat-declared delete on T hides the base's C++ overloads (class-scope lookup).
        const bool ownCflat = HasCflatClassAllocFunction(typeName, "operator delete");
        for (const FunctionSymbol& sym : it->second)
        {
            if (ownCflat && sym.IsCxx) continue;
            if (sym.Variadic || sym.Parameters.empty() || !sym.Parameters[0].Pointer) continue;
            if (sym.Parameters.size() == 1 && oneArg == nullptr) oneArg = &sym;
            else if (sym.Parameters.size() == 2 && sized == nullptr && IsUsualSizedDeleteParam(sym.Parameters[1]))
                sized = &sym;
        }
        const FunctionSymbol* pick = oneArg != nullptr ? oneArg : (allocSize != nullptr ? sized : nullptr);
        if (pick == nullptr) return true;
        llvm::Function* fn = pick->Function != nullptr ? pick->Function : GetFunction(pick->UniqueName);
        const unsigned want = pick == sized ? 2u : 1u;
        if (fn == nullptr || fn->getFunctionType()->getNumParams() != want
            || !fn->getFunctionType()->getParamType(0)->isPointerTy())
            return true;
        std::vector<llvm::Value*> args{ builder->CreateBitCast(ptr, fn->getFunctionType()->getParamType(0)) };
        if (want == 2)
            args.push_back(builder->CreateZExtOrTrunc(allocSize, fn->getFunctionType()->getParamType(1)));
        builder->CreateCall(fn->getFunctionType(), fn, args);
        return true;
}

void LLVMBackend::NoteUnwindArrayPrefix(llvm::Value* base, llvm::Type* elemTy, llvm::Value* count,
                                        const std::string& elemTypeName)
{
        if (!cppInteropUsed_ || base == nullptr || elemTy == nullptr || count == nullptr
            || builder->GetInsertBlock() == nullptr)
            return;
        // Element 0 has nothing built before it: no entry, so no invoke with an empty pad.
        if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(count); c != nullptr && c->isZero()) return;
        if (!HasNonTrivialDestructor(elemTypeName)) return;
        unwindPartial_.push_back({ UnwindPartialEntry::Kind::ArrayPrefix, base, elemTypeName,
                                   builder->GetInsertBlock()->getParent(), 0, count, elemTy });
}

void LLVMBackend::EmitArrayConstructionWalk(llvm::Value* base, llvm::Type* elemTy, uint64_t n,
                                            const std::string& elemTypeName,
                                            const std::function<void(llvm::Value*)>& emitElem)
{
        EmitFixedArrayElementWalk(*builder, base, elemTy, n,
            [&](llvm::Value* elemPtr, llvm::Value* index) {
                UnwindPartialScope builtElements(*this);
                NoteUnwindArrayPrefix(base, elemTy, index, elemTypeName);
                emitElem(elemPtr);
            });
}

bool LLVMBackend::FrameOwesUnwindCleanup()
{
        auto* insertBlock = builder->GetInsertBlock();
        llvm::Function* fn = insertBlock->getParent();
        for (const auto& e : unwindPartial_)
            if (e.Fn == fn) return true;
        if (fn != currentFunction) return false;
        {
            std::optional<llvm::DominatorTree> domTree;
            for (const auto& t : pendingOwnedStructTemps)
                if (t.Alloca != nullptr && OwnedTempDominatesHere(t.Block, insertBlock, domTree))
                    return true;
            for (const auto& [v, bb] : pendingOwnedStringTemps)
                if (v != nullptr && !UnwindTempConsumedByCall(v)
                    && OwnedTempDominatesHere(bb, insertBlock, domTree))
                    return true;
            for (const auto& [v, bb] : pendingOwnedClosureTemps)
                if (v != nullptr && !UnwindTempConsumedByCall(v)
                    && OwnedTempDominatesHere(bb, insertBlock, domTree))
                    return true;
            for (const auto& t : pendingOwnedPtrTemps)
                if (t.Value != nullptr && !UnwindTempConsumedByCall(t.Value)
                    && OwnedTempDominatesHere(t.Block, insertBlock, domTree))
                    return true;
        }
        for (auto it = stackNamedVariable.rbegin(); it != stackNamedVariable.rend(); ++it)
        {
            if (!it->lockCleanups.empty() || it->heldTemps) return true;
            const uint64_t floor = UnwindInitFloorForDepth((size_t)(stackNamedVariable.rend() - it));
            for (const auto& [name, nv] : it->namedVariable)
                if (nv.DeclSequence < floor && OwnsDroppableResource(nv)) return true;
            for (const auto& [name, nv] : it->functionArgument)
            {
                if (nv.Storage == nullptr) continue;
                if (nv.TypeAndValue.IsFatInterfaceValue() ? IsOwningInterfaceValue(nv)
                        : (IsOwnedAtScopeExit(nv) || nv.IsOwningString || nv.IsOwningStruct))
                    return true;
            }
            if (it->isFunction) break;
        }
        return false;
}

namespace
{
    struct UnwindOperandIdentity
    {
        enum class Kind { External, Block, Instruction, Scratch } kind = Kind::External;
        const llvm::Value* external = nullptr;
        size_t block = 0;
        size_t instruction = 0;
        bool operator==(const UnwindOperandIdentity&) const = default;
    };

    // Built once per pad link (hot: invokes x live locals), so one small inline map, not three
    // node-based ones. Region blocks/instructions win over a scratch slot, as before.
    struct UnwindRegionIndex
    {
        llvm::SmallDenseMap<const llvm::Value*, UnwindOperandIdentity, 32> ids;

        UnwindRegionIndex(const std::vector<llvm::BasicBlock*>& region,
                          const std::vector<llvm::AllocaInst*>& scratchAllocas)
        {
            for (size_t bi = 0; bi < region.size(); ++bi)
            {
                ids.try_emplace(region[bi], UnwindOperandIdentity{ UnwindOperandIdentity::Kind::Block, nullptr, bi, 0 });
                size_t ii = 0;
                for (const llvm::Instruction& inst : *region[bi])
                    ids.try_emplace(&inst, UnwindOperandIdentity{ UnwindOperandIdentity::Kind::Instruction, nullptr, bi, ii++ });
            }
            for (size_t si = 0; si < scratchAllocas.size(); ++si)
                ids.try_emplace(scratchAllocas[si], UnwindOperandIdentity{ UnwindOperandIdentity::Kind::Scratch, nullptr, si, 0 });
        }

        UnwindOperandIdentity Operand(const llvm::Value* value) const
        {
            if (auto it = ids.find(value); it != ids.end()) return it->second;
            return { UnwindOperandIdentity::Kind::External, value, 0, 0 };
        }
    };

    static uint64_t UnwindHashMix(uint64_t hash, uint64_t value)
    {
        return hash ^ (value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2));
    }

    static uint64_t UnwindRegionHash(const std::vector<llvm::BasicBlock*>& region, const UnwindRegionIndex& index)
    {
        uint64_t hash = region.size();
        for (const llvm::BasicBlock* bb : region)
        {
            hash = UnwindHashMix(hash, 0xb10cULL);
            for (const llvm::Instruction& inst : *bb)
            {
                hash = UnwindHashMix(hash, inst.getOpcode());
                hash = UnwindHashMix(hash, reinterpret_cast<std::uintptr_t>(inst.getType()));
                for (const llvm::Use& use : inst.operands())
                {
                    const auto operand = index.Operand(use.get());
                    hash = UnwindHashMix(hash, (uint64_t)operand.kind);
                    if (operand.kind == UnwindOperandIdentity::Kind::External)
                        hash = UnwindHashMix(hash, reinterpret_cast<std::uintptr_t>(operand.external));
                    else
                    {
                        hash = UnwindHashMix(hash, operand.block);
                        hash = UnwindHashMix(hash, operand.instruction);
                    }
                }
                llvm::SmallVector<std::pair<unsigned, llvm::MDNode*>, 4> metadata;
                inst.getAllMetadata(metadata);
                for (const auto& item : metadata) hash = UnwindHashMix(hash, item.first);
                hash = UnwindHashMix(hash, reinterpret_cast<std::uintptr_t>(inst.getDebugLoc().get()));
            }
        }
        return hash;
    }

    static bool SameUnwindRegion(const std::vector<llvm::BasicBlock*>& left,
                                 const std::vector<llvm::AllocaInst*>& leftScratch, const UnwindRegionIndex& li,
                                 const std::vector<llvm::BasicBlock*>& right,
                                 const std::vector<llvm::AllocaInst*>& rightScratch)
    {
        if (left.size() != right.size() || leftScratch.size() != rightScratch.size()) return false;
        for (size_t si = 0; si < leftScratch.size(); ++si)
            if (leftScratch[si]->getAllocatedType() != rightScratch[si]->getAllocatedType()
                || leftScratch[si]->getAlign() != rightScratch[si]->getAlign())
                return false;
        UnwindRegionIndex ri(right, rightScratch);
        auto sameOperand = [&](const llvm::Value* a, const llvm::Value* b) {
            return li.Operand(a) == ri.Operand(b);
        };
        for (size_t bi = 0; bi < left.size(); ++bi)
        {
            auto ai = left[bi]->begin(), be = right[bi]->begin();
            for (; ai != left[bi]->end() && be != right[bi]->end(); ++ai, ++be)
            {
                const llvm::Instruction& a = *ai;
                const llvm::Instruction& b = *be;
                if (!a.isSameOperationAs(&b) || a.getType() != b.getType()
                    || a.getNumOperands() != b.getNumOperands()
                    || a.getDebugLoc().get() != b.getDebugLoc().get())
                    return false;
                if (auto* ac = llvm::dyn_cast<llvm::CmpInst>(&a))
                {
                    auto* bc = llvm::dyn_cast<llvm::CmpInst>(&b);
                    if (bc == nullptr || ac->getPredicate() != bc->getPredicate()) return false;
                }
                auto* acall = llvm::dyn_cast<llvm::CallBase>(&a);
                auto* bcall = llvm::dyn_cast<llvm::CallBase>(&b);
                if ((acall == nullptr) != (bcall == nullptr)
                    || (acall != nullptr && !sameOperand(acall->getCalledOperand(), bcall->getCalledOperand())))
                    return false;
                llvm::SmallVector<std::pair<unsigned, llvm::MDNode*>, 4> am, bm;
                a.getAllMetadata(am);
                b.getAllMetadata(bm);
                if (am.size() != bm.size()) return false;
                for (size_t mi = 0; mi < am.size(); ++mi)
                    if (am[mi].first != bm[mi].first) return false;
                for (unsigned oi = 0; oi < a.getNumOperands(); ++oi)
                    if (!sameOperand(a.getOperand(oi), b.getOperand(oi))) return false;
            }
            if (ai != left[bi]->end() || be != right[bi]->end()) return false;
        }
        return true;
    }

    static void EraseUnwindRegion(const std::vector<llvm::BasicBlock*>& region)
    {
        std::unordered_set<llvm::BasicBlock*> members(region.begin(), region.end());
        for (llvm::BasicBlock* block : region)
        {
            auto* terminator = block->getTerminatorOrNull();
            if (terminator == nullptr) continue;
            std::unordered_set<llvm::BasicBlock*> successors;
            for (llvm::BasicBlock* successor : llvm::successors(block))
                if (!members.count(successor)) successors.insert(successor);
            // Order-free: each call edits only that successor's phis.
            for (llvm::BasicBlock* successor : successors)
                successor->removePredecessor(block, true);
        }
        for (llvm::BasicBlock* block : region) block->dropAllReferences();
        for (llvm::BasicBlock* block : region) block->eraseFromParent();
    }
}

LLVMBackend::UnwindChainState& LLVMBackend::ChainStateFor(llvm::Function* fn)
{
        UnwindChainState& chain = unwindChains_[fn];
        // A null handle: a new function, or one reusing a freed function's address.
        if ((llvm::Value*)chain.Fn != fn) chain = UnwindChainState{ fn };
        return chain;
    }

/*
 * Execution order of a full scope exit: innermost scope first, each scope's locals newest first,
 * then its owning arguments and lock releases (EmitDestructorsForScope, one unit per local so a
 * chain shares every suffix). `unwindFloors` skips locals whose declaration is still in progress.
 */
void LLVMBackend::CollectScopeCleanupUnits(std::vector<CleanupUnit>& units, bool unwindFloors)
{
        std::string context;
        AppendCleanupContextKey(context);
        std::vector<std::pair<uint64_t, const NamedVariable*>> locals;
        for (auto it = stackNamedVariable.rbegin(); it != stackNamedVariable.rend(); ++it)
        {
            const uint64_t floor = unwindFloors
                ? UnwindInitFloorForDepth((size_t)(stackNamedVariable.rend() - it)) : UINT64_MAX;
            locals.clear();
            for (const auto& entry : it->namedVariable)
                // What emits nothing would be an empty region that resolves to its continuation.
                if (entry.second.DeclSequence < floor && !DropValueEmitsNothing(entry.second))
                    locals.emplace_back(entry.second.DeclSequence, &entry.second);
            std::ranges::sort(locals, std::ranges::greater{}, &std::pair<uint64_t, const NamedVariable*>::first);
            for (const auto& [sequence, local] : locals)
            {
                std::string key = context + "L";
                AppendCleanupKey(key, *local);
                units.push_back({ [this, local = local] { DropLocalAtScopeExit(*local); }, std::move(key) });
            }
            const StackState* frame = &*it;
            std::string key = context + "F";
            for (const auto& [name, arg] : frame->functionArgument) AppendCleanupKey(key, arg);
            if (const ScopeHeldTemps* held = frame->heldTemps.get())
                key.append(reinterpret_cast<const char*>(&held), sizeof(held));
            for (const auto& lock : frame->lockCleanups)
            {
                key.append(reinterpret_cast<const char*>(&lock.UnlockFn), sizeof(lock.UnlockFn));
                key.append(reinterpret_cast<const char*>(&lock.MutexPtr), sizeof(lock.MutexPtr));
            }
            units.push_back({ [this, frame] { EmitScopeArgumentAndLockCleanups(*frame); }, std::move(key) });
            if (it->isFunction) break;
        }
    }

namespace
{
    template <typename T>
    void AppendKeyBytes(std::string& key, const T& value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        key.append(reinterpret_cast<const char*>(&value), sizeof(T));
    }

    void AppendKeyString(std::string& key, const std::string& value)
    {
        AppendKeyBytes(key, value.size());
        key += value;
    }
}

/*
 * Every NamedVariable input of DropValue / EmitScopeArgumentAndLockCleanups and their emitters.
 * A field an emitter starts reading must be added here, or a memoized region goes stale;
 * CFLAT_VERIFY_UNWIND_MEMO=1 re-emits on every hit and aborts on a mismatch.
 */
void LLVMBackend::AppendCleanupKey(std::string& key, const NamedVariable& v) const
{
        const TypeAndValue& t = v.TypeAndValue;
        AppendKeyBytes(key, v.DeclSequence);
        AppendKeyBytes(key, v.BaseType);
        AppendKeyBytes(key, v.Storage);
        AppendKeyBytes(key, v.RarePtrs.get().ConditionalDropFlag);
        AppendKeyBytes(key, v.RarePtrs.get().RefCountStorage);
        AppendKeyBytes(key, v.RarePtrs.get().RawArrayLength);
        AppendKeyBytes(key, v.RawArrayLengthStorage);
        AppendKeyBytes(key, v.OwnFlag);
        AppendKeyBytes(key, v.AllocAlignment);
        const bool flags[] = {
            v.IsStaticLocal, v.IsRangeForBorrow, v.IsOwning, v.OwnsInterfaceBox,
            v.AllocatedByRawNewArray, v.BorrowsOwnedString, v.IsAliasBorrow, v.IsMoved,
            v.ExplicitlyMovedNull, v.OwnFlagActive, v.IsOwningString, v.IsOwningStruct,
            v.BorrowSuppressedOwner,
            t.Pointer, t.ElemPointer, t.IsInterface, t.IsInterfacePointer, t.IsArrayView,
            t.IsUnique, t.IsAlias, t.IsNullable };
        AppendKeyBytes(key, flags);
        AppendKeyBytes(key, t.PointerDepth);
        AppendKeyBytes(key, t.ConstArraySize);
        AppendKeyBytes(key, t.AllocAlignValue);
        AppendKeyString(key, t.TypeName);
        // DropNonLocalViewFields: the view-field ownership entries rooted at this storage, in the
        // order it reads them (an entry registered after a memoized emission must miss the memo).
        if (v.Storage == nullptr) return;
        for (auto it = nonLocalViewOwnershipStates_.rbegin(); it != nonLocalViewOwnershipStates_.rend(); ++it)
        {
            if (it->RootStorage != v.Storage) continue;
            AppendKeyBytes(key, it->Function);
            AppendKeyBytes(key, it->BaseType);
            AppendKeyBytes(key, it->OwnFlag);
            AppendKeyBytes(key, it->RawArrayLengthStorage);
            AppendKeyBytes(key, it->RefCountStorage);
            AppendKeyBytes(key, it->AllocAlignment);
            const TypeAndValue& f = it->FieldType;
            const bool fieldFlags[] = { f.Pointer, f.ElemPointer, f.IsInterface, f.IsInterfacePointer,
                f.IsArrayView, f.IsUnique, f.IsAlias, f.IsNullable };
            AppendKeyBytes(key, fieldFlags);
            AppendKeyBytes(key, f.PointerDepth);
            AppendKeyBytes(key, f.ConstArraySize);
            AppendKeyBytes(key, f.AllocAlignValue);
            AppendKeyString(key, f.TypeName);
            AppendKeyBytes(key, it->AddressPath.size());
            for (const auto& step : it->AddressPath)
            {
                AppendKeyBytes(key, step.IsLoad);
                AppendKeyBytes(key, step.SourceType);
                AppendKeyBytes(key, step.LoadType);
                AppendKeyBytes(key, step.Indices.size());
                for (llvm::Value* index : step.Indices) AppendKeyBytes(key, index);
            }
        }
    }

size_t LLVMBackend::UnwindChainState::MemoKeyHash::operator()(const std::string& key) const
{
        return (size_t)llvm::xxh3_64bits(llvm::StringRef(key));
    }

// Backend state the emitters read beyond the variable, shared by every unit of one chain walk.
void LLVMBackend::AppendCleanupContextKey(std::string& key) const
{
        AppendKeyBytes(key, emittingUnwindCleanup_);
        AppendKeyBytes(key, returnedStructDtorSkipAlloca);
        AppendKeyBytes(key, returnedStructDtorShellAlloca);
        AppendKeyBytes(key, returnedStructDtorShellFunction);
        // Type epoch: a new struct (an instantiation) can change a destructor answer.
        AppendKeyBytes(key, dataStructures.size());
    }

/*
 * Normal-path counterpart of the pad chain, clang's cleanup destinations: a large function's
 * every `return` re-destroying all live locals is O(returns x locals) IR. The return stores its
 * value in a per-type slot shared by all returns (one slot keeps mem2reg linear) and its id in
 * `cleanup.dest`, enters the shared chain, and the dispatch switch resumes its own tail, where
 * the caller lowers the reloaded value exactly as before. Small frames stay inline.
 */
bool LLVMBackend::ChainReturnCleanups(llvm::Value*& value)
{
        if (autoReturnCapture.has_value() || suppressErrors_ || currentFunction == nullptr
            || !IsInsertBlockLive() || builder->GetInsertBlock()->getParent() != currentFunction)
            return false;
        size_t locals = 0;
        for (auto it = stackNamedVariable.rbegin(); it != stackNamedVariable.rend(); ++it)
        {
            locals += it->namedVariable.size();
            if (it->isFunction) break;
        }
        if (locals < 4) return false;

        llvm::Function* fn = currentFunction;
        UnwindChainState& chain = ChainStateFor(fn);
        auto* i32Ty = builder->getInt32Ty();
        if (chain.Dispatch == nullptr || chain.DestSlot == nullptr)
        {
            llvm::AllocaInst* dest = AllocaAtEntry(i32Ty, nullptr, "cleanup.dest");
            auto* dispatch = llvm::BasicBlock::Create(*context, "return.dispatch", fn);
            auto* trap = llvm::BasicBlock::Create(*context, "return.dispatch.default", fn);
            llvm::IRBuilder<> db(dispatch);
            db.CreateSwitch(db.CreateLoad(i32Ty, dest, "cleanup.dest.v"), trap);
            llvm::IRBuilder<>(trap).CreateUnreachable();
            chain.DestSlot = dest;
            chain.Dispatch = dispatch;
        }
        llvm::BasicBlock* origin = builder->GetInsertBlock();
        llvm::AllocaInst* valueSlot = nullptr;
        if (value != nullptr)
        {
            llvm::WeakVH& handle = chain.ReturnSlots[value->getType()];
            if (handle == nullptr) handle = AllocaAtEntry(value->getType(), nullptr, "return.value");
            valueSlot = llvm::cast<llvm::AllocaInst>(handle);
            builder->CreateStore(value, valueSlot);
        }
        const uint32_t id = chain.NextDest++;
        builder->CreateStore(llvm::ConstantInt::get(i32Ty, id), chain.DestSlot);

        const llvm::DebugLoc savedLoc = builder->getCurrentDebugLocation();
        if (currentSubprogram)
            builder->SetCurrentDebugLocation(llvm::DILocation::get(
                *context, currentSubprogram->getLine(), 0, currentSubprogram));
        std::vector<CleanupUnit> units;
        CollectScopeCleanupUnits(units, /*unwindFloors*/ false);
        auto* dispatch = llvm::cast<llvm::BasicBlock>(chain.Dispatch);
        llvm::BasicBlock* target = dispatch;
        for (auto it = units.rbegin(); it != units.rend(); ++it)
            target = ChainUnwindCleanup(chain, target, *it);
        builder->SetCurrentDebugLocation(savedLoc);

        builder->SetInsertPoint(origin);
        builder->CreateBr(target);
        auto* tail = llvm::BasicBlock::Create(*context, "return.tail", fn);
        llvm::cast<llvm::SwitchInst>(dispatch->getTerminator())->addCase(
            llvm::ConstantInt::get(i32Ty, id), tail);
        builder->SetInsertPoint(tail);
        if (valueSlot != nullptr) value = builder->CreateLoad(value->getType(), valueSlot, "return.value.v");
        return true;
    }

/*
 * One link of the shared unwind cleanup chain. `emit` runs in a fresh block; the region is every
 * block reachable from it short of `target`. An identical cached region (same instructions over
 * the same outside operands, `target` included) replaces it, so a pad reuses the chain suffix of
 * every still-live local instead of re-emitting it - clang's EH cleanup chaining. Sharing is
 * sound: each outside operand dominated every pad that emitted the region, hence the region.
 */
llvm::BasicBlock* LLVMBackend::ChainUnwindCleanup(UnwindChainState& chain, llvm::BasicBlock* target,
                                                  const CleanupUnit& unit, bool funclet)
{
        static const bool verifyMemo = std::getenv("CFLAT_VERIFY_UNWIND_MEMO") != nullptr;
        std::string memoKey;
        llvm::BasicBlock* memoHit = nullptr;
        if (!unit.Key.empty())
        {
            memoKey = unit.Key;
            AppendKeyBytes(memoKey, target);
            AppendKeyBytes(memoKey, funclet);
            AppendKeyBytes(memoKey, builder->getCurrentDebugLocation().get());
            if (auto it = chain.Memo.find(memoKey); it != chain.Memo.end())
            {
                // A result or continuation since erased (or a freed address reused) is no hit.
                if (it->second.Result != nullptr && (llvm::Value*)it->second.Target == target)
                    memoHit = llvm::cast<llvm::BasicBlock>((llvm::Value*)it->second.Result);
                if (memoHit != nullptr && !verifyMemo) return memoHit;
                if (memoHit == nullptr) chain.Memo.erase(it);
            }
        }
        const size_t errorsBefore = emitErrorCount_;
        // Records the region this emission resolved to; CFLAT_VERIFY_UNWIND_MEMO checks a hit.
        auto finish = [&](llvm::BasicBlock* result, bool memoizable) {
            if (memoHit != nullptr && result != memoHit)
                llvm::report_fatal_error(llvm::Twine("unwind cleanup memo mismatch in ") + chain.Fn->getName());
            if (memoizable && memoHit == nullptr && !memoKey.empty() && emitErrorCount_ == errorsBefore)
                chain.Memo[memoKey] = { result, target };
            return result;
        };
        const std::function<void()>& emit = unit.Emit;
        // Not the insert block: the previous link may have erased it as a duplicate.
        llvm::Function* fn = llvm::cast<llvm::Function>((llvm::Value*)chain.Fn);
        auto* entry = llvm::BasicBlock::Create(*context, "unwind.scope", fn);
        builder->SetInsertPoint(entry);
        // Windows: a sibling funclet of the pad that unwinds into it, its calls bundled to it.
        llvm::CleanupPadInst* pad = nullptr;
        llvm::IRBuilderBase::OperandBundlesGuard operandBundlesGuard(*builder);
        llvm::SmallVector<llvm::Value*, 1> funcletInputs;
        llvm::SmallVector<llvm::OperandBundleDef, 1> funcletBundles;
        if (funclet)
        {
            pad = builder->CreateCleanupPad(llvm::ConstantTokenNone::get(*context), {}, "unwind.pad");
            funcletInputs.push_back(pad);
            funcletBundles.emplace_back("funclet", funcletInputs);
            builder->setDefaultOperandBundles(funcletBundles);
        }
        std::vector<llvm::AllocaInst*> scratch;
        auto* outerRecorder = unwindScratchAllocas_;
        unwindScratchAllocas_ = &scratch;
        emit();
        unwindScratchAllocas_ = outerRecorder;
        // A kept region's scratch belongs to an enclosing region's emission too (a normal-path
        // cleanup whose destructor call grew its own pad chain).
        auto keep = [&](llvm::BasicBlock* result) {
            if (outerRecorder != nullptr) outerRecorder->insert(outerRecorder->end(), scratch.begin(), scratch.end());
            return result;
        };
        const bool live = IsInsertBlockLive();
        if (live && funclet) builder->CreateCleanupRet(pad, target);
        else if (live) builder->CreateBr(target);
        // Only blocks this emission appended are the region's; reaching any other block (an
        // existing chain link of a nested pad, say) makes it unshareable.
        llvm::SmallPtrSet<llvm::BasicBlock*, 8> created;
        for (llvm::BasicBlock* b = entry; b != nullptr; b = b->getNextNode()) created.insert(b);
        std::vector<llvm::BasicBlock*> region;
        llvm::SmallPtrSet<llvm::BasicBlock*, 8> seen{ entry };
        region.push_back(entry);
        bool foreign = false;
        for (size_t i = 0; i < region.size() && !foreign; ++i)
        {
            if (cflat_llvm::GetTerminatorOrNull(region[i]) == nullptr) continue;
            for (llvm::BasicBlock* succ : llvm::successors(region[i]))
            {
                if (succ == target || !seen.insert(succ).second) continue;
                if (!created.contains(succ)) { foreign = true; break; }
                region.push_back(succ);
            }
        }
        // Ends dead (never continues), or leaves its own blocks: keep as is.
        if (!live || foreign) return finish(keep(entry), false);
        // A scratch slot must be private to the region to be renamed or erased with it.
        llvm::SmallPtrSet<llvm::BasicBlock*, 8> members(region.begin(), region.end());
        for (llvm::AllocaInst* slot : scratch)
            for (llvm::User* user : slot->users())
                if (auto* inst = llvm::dyn_cast<llvm::Instruction>(user); inst == nullptr || !members.contains(inst->getParent()))
                    return finish(keep(entry), false);
        // A nested invoke's pad was built from the whole scope stack, not just this unit's inputs.
        bool nestedEh = false;
        for (llvm::BasicBlock* block : region)
            for (const llvm::Instruction& inst : *block)
                if (llvm::isa<llvm::InvokeInst>(inst) || (inst.isEHPad() && &inst != pad)) nestedEh = true;
        auto eraseRegion = [&] {
            EraseUnwindRegion(region);
            for (llvm::AllocaInst* slot : scratch)
                if (slot->use_empty()) slot->eraseFromParent();
        };
        if (region.size() == 1 && entry->size() == (funclet ? 2u : 1u) && scratch.empty())
        {
            eraseRegion();
            return finish(target, !nestedEh);
        }
        const UnwindRegionIndex index(region, scratch);
        auto& candidates = chain.Regions[UnwindRegionHash(region, index)];
        for (auto& candidate : candidates)
        {
            std::vector<llvm::BasicBlock*> blocks;
            for (auto& handle : candidate.Blocks)
                if (handle != nullptr) blocks.push_back(llvm::cast<llvm::BasicBlock>(handle));
            std::vector<llvm::AllocaInst*> slots;
            for (auto& handle : candidate.Scratch)
                if (handle != nullptr) slots.push_back(llvm::cast<llvm::AllocaInst>(handle));
            if (blocks.size() != candidate.Blocks.size() || slots.size() != candidate.Scratch.size()
                || !SameUnwindRegion(region, scratch, index, blocks, slots))
                continue;
            eraseRegion();
            return finish(blocks.front(), !nestedEh);
        }
        candidates.push_back({ { region.begin(), region.end() }, { scratch.begin(), scratch.end() } });
        return finish(keep(entry), !nestedEh);
    }

llvm::CallBase* LLVMBackend::CreateCallOrInvoke(llvm::FunctionType* fnTy, llvm::Value* callee,
                                                llvm::ArrayRef<llvm::Value*> args, bool mayUnwind,
                                                const llvm::Twine& name,
                                                bool calleeHasCFlatDefinition)
{
        auto markCFlatBodyCall = [calleeHasCFlatDefinition](llvm::CallBase* call) {
            if (calleeHasCFlatDefinition) call->addFnAttr(llvm::Attribute::NoBuiltin);
            return call;
        };
        if (!mayUnwind || !cppInteropUsed_ || emittingUnwindCleanup_ || !IsInsertBlockLive()
            || currentFunction == nullptr)
            return markCFlatBodyCall(builder->CreateCall(fnTy, callee, args, name));
        // A synthesized helper emitted out of line (a struct copy) owes only its partial
        // construction; the scope walk and statement temps belong to currentFunction.
        llvm::Function* fn = builder->GetInsertBlock()->getParent();
        const bool ownFrame = fn == currentFunction;
        llvm::Function* personality = GetTargetEhPersonality();
        if (personality == nullptr
            || (fn->hasPersonalityFn() && fn->getPersonalityFn() != personality)
            || !FrameOwesUnwindCleanup())
            return markCFlatBodyCall(builder->CreateCall(fnTy, callee, args, name));

        UnwindChainState& chain = ChainStateFor(fn);

        auto* padBB = llvm::BasicBlock::Create(*context, "unwind.cleanup", fn);
        auto* contBB = llvm::BasicBlock::Create(*context, "invoke.cont", fn);
        auto* invoke = builder->CreateInvoke(fnTy, callee, contBB, padBB, args, name);
        if (calleeHasCFlatDefinition) invoke->addFnAttr(llvm::Attribute::NoBuiltin);
        if (!fn->hasPersonalityFn()) fn->setPersonalityFn(personality);

        // Pad code is not part of the user's call: no call it emits may leave last-call state behind.
        struct LastCallStateScope
        {
            LLVMBackend& b;
            TypeAndValue returnType = b.lastCallReturnType;
            int returnValueCv = b.lastCallReturnValueCv_;
            llvm::Value* uniqueResult = b.lastUniqueOwningCallResult;
            bool returnsOwned = b.lastCallReturnsOwned;
            bool owningResult = b.lastOwningResult;
            bool movedFromSlot = b.lastMovedFromContainerSlot;
            uint64_t allocAlign = b.lastAllocAlignment;
            uint64_t returnsAllocAlign = b.lastCallReturnsAllocAlign;
            std::vector<std::string> requiredLocks = b.lastCallRequiredLocks;
            std::vector<std::string> parameterNames = b.lastCallParameterNames;
            bool isBonded = b.lastCallIsBonded;
            bool bondByAddress = b.lastCallBondByAddress;
            std::vector<std::string> bondedSources = b.lastCallBondedSources;
            std::vector<std::pair<llvm::Value*, std::string>> closureLenders = b.lastCallCxxClosureLenders_;
            llvm::Value* cxxRetTemp = b.lastCxxRetTemp_;
            llvm::Value* cxxRetValue = b.lastCxxRetValue_;
            llvm::Value* loweredRetTemp = b.lastLoweredRetTemp_;
            llvm::Value* loweredRetValue = b.lastLoweredRetValue_;
            llvm::Value* inPlaceRetTemp = b.lastLoweredInPlaceRetTemp_;
            ~LastCallStateScope()
            {
                b.lastCallReturnType = std::move(returnType);
                b.lastCallReturnValueCv_ = returnValueCv;
                b.lastUniqueOwningCallResult = uniqueResult;
                b.lastCallReturnsOwned = returnsOwned;
                b.lastOwningResult = owningResult;
                b.lastMovedFromContainerSlot = movedFromSlot;
                b.lastAllocAlignment = allocAlign;
                b.lastCallReturnsAllocAlign = returnsAllocAlign;
                b.lastCallRequiredLocks = std::move(requiredLocks);
                b.lastCallParameterNames = std::move(parameterNames);
                b.lastCallIsBonded = isBonded;
                b.lastCallBondByAddress = bondByAddress;
                b.lastCallBondedSources = std::move(bondedSources);
                b.lastCallCxxClosureLenders_ = std::move(closureLenders);
                b.lastCxxRetTemp_ = cxxRetTemp;
                b.lastCxxRetValue_ = cxxRetValue;
                b.lastLoweredRetTemp_ = loweredRetTemp;
                b.lastLoweredRetValue_ = loweredRetValue;
                b.lastLoweredInPlaceRetTemp_ = inPlaceRetTemp;
            }
        } lastCallStateScope{ *this };

        const llvm::DebugLoc savedLoc = builder->getCurrentDebugLocation();
        builder->SetInsertPoint(padBB);
        emittingUnwindCleanup_ = true;
        // A diagnostic thrown mid-pad must not leave normal scope exits skipping locals.
        struct PadStateReset
        {
            LLVMBackend& b;
            ~PadStateReset() { b.emittingUnwindCleanup_ = false; b.unwindSkipSeqFloor_ = UINT64_MAX; }
        } padStateReset{ *this };
        const bool funclet = targetWindows_;
        llvm::Value* pad = nullptr;
        llvm::BasicBlock* unwindTarget = nullptr;
        if (funclet)
            pad = builder->CreateCleanupPad(llvm::ConstantTokenNone::get(*context), {}, "unwind.pad");
        else
        {
            auto* lpTy = llvm::StructType::get(*context, { builder->getPtrTy(), builder->getInt32Ty() });
            auto* lp = builder->CreateLandingPad(lpTy, 0, "unwind.lp");
            lp->setCleanup(true);
            pad = lp;
            if (chain.ExceptionSlot == nullptr || chain.ResumeBlock == nullptr)
            {
                llvm::AllocaInst* slot = AllocaAtEntry(lpTy, nullptr, "unwind.exception");
                auto* resume = llvm::BasicBlock::Create(*context, "unwind.resume", fn);
                llvm::IRBuilder<> resumeBuilder(resume);
                resumeBuilder.CreateResume(resumeBuilder.CreateLoad(lpTy, slot, "unwind.exn"));
                chain.ExceptionSlot = slot;
                chain.ResumeBlock = resume;
            }
            builder->CreateStore(pad, chain.ExceptionSlot);
            unwindTarget = llvm::cast<llvm::BasicBlock>(chain.ResumeBlock);
        }
        llvm::IRBuilderBase::OperandBundlesGuard operandBundlesGuard(*builder);
        llvm::SmallVector<llvm::Value*, 1> funcletInputs;
        llvm::SmallVector<llvm::OperandBundleDef, 1> funcletBundles;
        if (auto* cleanupPad = llvm::dyn_cast<llvm::CleanupPadInst>(pad))
        {
            // Calls in a Windows cleanup funclet must name its token; landingpads have none.
            funcletInputs.push_back(cleanupPad);
            funcletBundles.emplace_back("funclet", funcletInputs);
            builder->setDefaultOperandBundles(funcletBundles);
        }
        // The object under construction first (newest entry first), as C++ unwinds a
        // constructor's finished subobjects before the full-expression's temporaries.
        for (auto it = unwindPartial_.rbegin(); it != unwindPartial_.rend(); ++it)
            if (it->Fn == fn && IsInsertBlockLive()) EmitUnwindPartialRelease(*it);
        llvm::BasicBlock* cleanupExitBB = builder->GetInsertBlock();
        if (ownFrame)
        {
            // Then the statement's temps still OWNED at the invoke, in the same order as the
            // normal flush; never include an argument this call hands to a sink parameter.
            auto* invokeBlock = invoke->getParent();
            auto unwindStructTemps = pendingOwnedStructTemps;
            ReverseFullExprTemps(unwindStructTemps, 0);
            for (const auto& t : unwindStructTemps)
            {
                std::optional<llvm::DominatorTree> domTree;
                if (t.Alloca == nullptr || UnwindTempConsumedByCall(t.Alloca)
                    || !IsInsertBlockLive()) continue;
                if (!OwnedTempDominatesHere(t.Block, invokeBlock, domTree)) continue;
                EmitOwnedStructTempFree(t);
            }
            {
                std::optional<llvm::DominatorTree> domTree;
                for (const auto& [v, bb] : pendingOwnedStringTemps)
                    if (v != nullptr && IsInsertBlockLive() && !UnwindTempConsumedByCall(v)
                        && OwnedTempDominatesHere(bb, invokeBlock, domTree))
                        EmitOwnedStringTempFree(v);
                for (const auto& [v, bb] : pendingOwnedClosureTemps)
                    if (v != nullptr && IsInsertBlockLive() && !UnwindTempConsumedByCall(v)
                        && OwnedTempDominatesHere(bb, invokeBlock, domTree))
                        EmitOwnedClosureTempFree(v);
            }
            for (const auto& t : pendingOwnedPtrTemps)
            {
                std::optional<llvm::DominatorTree> domTree;
                if (t.Value == nullptr || !IsInsertBlockLive() || UnwindTempConsumedByCall(t.Value))
                    continue;
                if (!OwnedTempDominatesHere(t.Block, invokeBlock, domTree)) continue;
                if (t.ConditionalSlot != nullptr) EmitOwnedConditionalPtrTempFree(t);
                else EmitOwnedPtrTempFree(t.Value, t.TypeName, t.AllocAlign, t.RawArrayCount, t.ReleaseGate);
            }
            cleanupExitBB = builder->GetInsertBlock();
            // Execution order: innermost scope first, each scope's locals newest first, then
            // its owning arguments and lock releases. Chained back to front so each link
            // knows its continuation; a pad then enters at the newest live local.
            std::vector<CleanupUnit> units;
            CollectScopeCleanupUnits(units, /*unwindFloors*/ true);
            // Cleanup code has no user location; one shared location lets -g share it too.
            if (currentSubprogram)
                builder->SetCurrentDebugLocation(llvm::DILocation::get(
                    *context, currentSubprogram->getLine(), 0, currentSubprogram));
            if (funclet)
            {
                // Windows: each link is a sibling cleanuppad; null continues to the caller.
                for (auto it = units.rbegin(); it != units.rend(); ++it)
                    unwindTarget = ChainUnwindCleanup(chain, unwindTarget, *it, /*funclet*/ true);
            }
            else
            {
                for (auto it = units.rbegin(); it != units.rend() && unwindTarget != nullptr; ++it)
                    unwindTarget = ChainUnwindCleanup(chain, unwindTarget, *it);
            }
            builder->SetInsertPoint(cleanupExitBB);
        }
        if (IsInsertBlockLive())
        {
            auto* cleanupPad = llvm::dyn_cast<llvm::CleanupPadInst>(pad);
            if (cleanupPad != nullptr && unwindTarget != nullptr && cleanupExitBB == padBB
                && &padBB->front() == cleanupPad && padBB->size() == 1)
            {
                // Nothing statement-local to release: the invoke unwinds straight into the chain.
                invoke->setUnwindDest(unwindTarget);
                padBB->eraseFromParent();
            }
            else if (cleanupPad != nullptr)
                builder->CreateCleanupRet(cleanupPad, unwindTarget);
            else if (unwindTarget != nullptr)
                builder->CreateBr(unwindTarget);
            else
                builder->CreateUnreachable();
        }
        builder->SetInsertPoint(contBB);
        RetargetStraightLineBlockFacts(invoke->getParent(), contBB);
        builder->SetCurrentDebugLocation(savedLoc);
        return invoke;
}

int LLVMBackend::MintAliasScope()
{
        llvm::MDBuilder mdb(*context);
        if (aliasDomain_ == nullptr)
            aliasDomain_ = mdb.createAnonymousAliasScopeDomain("cflat.view");
        auto* scope = mdb.createAnonymousAliasScope(aliasDomain_, "cflat.view.scope");
        aliasScopes_.push_back(scope);
        return (int)aliasScopes_.size() - 1;
    }

void LLVMBackend::AttachViewNoalias(llvm::Instruction* memInst, int scopeId)
{
        if (memInst == nullptr || scopeId < 0 || scopeId >= (int)aliasScopes_.size())
            return;
        std::vector<llvm::Metadata*> others;
        for (int i = 0; i < (int)aliasScopes_.size(); ++i)
            if (i != scopeId)
                others.push_back(aliasScopes_[i]);
        memInst->setMetadata(llvm::LLVMContext::MD_alias_scope,
            llvm::MDNode::get(*context, { aliasScopes_[scopeId] }));
        if (!others.empty())
            memInst->setMetadata(llvm::LLVMContext::MD_noalias, llvm::MDNode::get(*context, others));
    }

int LLVMBackend::GetOrMintViewScope(const std::string& originKey)
{
        if (originKey.empty())
            return -1;
        auto it = viewScopeByOrigin_.find(originKey);
        if (it != viewScopeByOrigin_.end())
            return it->second;
        int id = MintAliasScope();
        viewScopeByOrigin_.emplace(originKey, id);
        return id;
    }

LLVMBackend::~LLVMBackend()
{
        JoinCHeaderDiskCacheWriters();
        CompilerManager::Instance().Unregister(this);
        // An LSP slot replaced after a crash skipped its analysis' scope guards (SEH unwinds no
        // destructors): release its header-cache root or it stays in progress forever.
        EndActiveRoot();

        (void)builder.release();
        (void)module.release();

        // context is last to be released.
        (void)context.release();
    }

// ---- T407: constructor lambdas capturing `this` vs by-value copies of the object ----

bool LLVMBackend::MakeThisClosureCopySite(const std::string& typeName, ThisClosureCopyKind kind,
                                          ThisClosureCopySite& site)
{
        if (typeName.empty() || !IsDataStructure(typeName) || IsCppStructName(typeName)) return false;
        site.TypeName = typeName;
        site.Kind = kind;
        site.File = sourceFileName;
        site.Line = currentLine;
        site.Column = currentColumn;
        // Inside a generic body instantiated for the type: report at the use that instantiated it.
        if (const auto& origin = gts.activeInstantiationOrigin; origin.valid)
        {
            site.FromGenericAggregateBody = gts.genericStructTemplates.count(origin.templateName) != 0
                || gts.genericClassTemplates.count(origin.templateName) != 0;
            site.File = origin.file;
            site.Line = origin.line;
            site.Column = origin.column;
        }
        if (auto* block = builder->GetInsertBlock()) site.Function = block->getParent();
        if (!expectedError.empty() && expectedError != fileScopeExpectedError_)
            site.Owner = activeExpectScope_;
        return true;
}

void LLVMBackend::NoteThisClosureCopySite(const std::string& typeName, ThisClosureCopyKind kind,
                                          bool inPlaceCtor)
{
        ThisClosureCopySite site;
        if (!MakeThisClosureCopySite(typeName, kind, site)) return;
        site.InPlaceCtor = inPlaceCtor;
        if (kind == ThisClosureCopyKind::CtorReturn && site.Function != nullptr)
            byValueCtorStructs_[site.Function] = site;
        PushThisClosureCopySite(std::move(site));
}

void LLVMBackend::NoteThisClosureMemberCall(const llvm::Function* callee)
{
        if (callee == nullptr || builder->GetInsertBlock() == nullptr) return;
        if (!thisClosureMemberCallees_.contains(callee)) return;
        for (const auto& memberSite : thisClosureCopySites_)
        {
            if (memberSite.Kind == ThisClosureCopyKind::CtorReturn
                || !memberSite.FromGenericAggregateBody || memberSite.Function != callee)
                continue;
            ThisClosureCopySite callSite;
            if (!MakeThisClosureCopySite(memberSite.TypeName, memberSite.Kind, callSite))
                return;
            PushThisClosureCopySite(std::move(callSite));
            return;
        }
}

std::string LLVMBackend::ThisClosureStoringType(const std::string& typeName) const
{
        std::unordered_set<std::string> seen;
        std::function<std::string(const std::string&)> walk = [&](const std::string& name) {
            if (!seen.insert(name).second) return std::string();
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return std::string();
            if (it->second.StoresThisClosure) return name;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias)
                    continue;
                if (std::string found = walk(field.TypeName); !found.empty()) return found;
            }
            return std::string();
        };
        return walk(typeName);
}

bool LLVMBackend::ThisClosureSiteRefused(const ThisClosureCopySite& site) const
{
        if (site.Kind != ThisClosureCopyKind::CtorReturn)
        {
            if (site.FromGenericAggregateBody) return false;
            if (auto it = byValueCtorStructs_.find(site.Function); it != byValueCtorStructs_.end()
                && ThisClosureSiteRefused(it->second))
                return false;
        }
        else if (site.InPlaceCtor && StructStoresClosureField(site.TypeName)) return false;
        return !ThisClosureStoringType(site.TypeName).empty();
}

void LLVMBackend::ReportThisClosureCopySite(const ThisClosureCopySite& site)
{
        if (!ThisClosureSiteRefused(site)) return;
        const std::string owner = ThisClosureStoringType(site.TypeName);
        if (owner.empty()) return;
        ReportingFileScope fileScope(this, site.File, site.Line, site.Column);
        const std::string type = SpellType(*this, TypeAndValue{ .TypeName = site.TypeName });
        const std::string ownerType = SpellType(*this, TypeAndValue{ .TypeName = owner });
        switch (site.Kind)
        {
        case ThisClosureCopyKind::Copy:
            LogErrorMessage("copying '{}' would leave its stored closure pointing at the original "
                "object ('this' captured in {}'s constructor); pass it by pointer or move it",
                { type, ownerType });
            break;
        case ThisClosureCopyKind::FreshStore:
            LogErrorMessage("moving a new '{}' out of its temporary would leave its stored closure "
                "pointing at the temporary ('this' captured in {}'s constructor); construct it in "
                "place (a declaration, a field or element initializer) or with 'new'",
                { type, ownerType });
            break;
        case ThisClosureCopyKind::FreshArgument:
            LogErrorMessage("passing a new '{}' by value would leave its stored closure pointing at "
                "the temporary ('this' captured in {}'s constructor); declare it as a local and "
                "pass a pointer to it", { type, ownerType });
            break;
        case ThisClosureCopyKind::Return:
            LogErrorMessage("returning '{}' by value would leave its stored closure pointing at the "
                "returned-from object ('this' captured in {}'s constructor); return a pointer (for "
                "example from 'new') instead", { type, ownerType });
            break;
        case ThisClosureCopyKind::CtorReturn:
            if (InPlaceCtorRefusesThisEscape(site.TypeName))
            {
                LogErrorMessage("the constructor of '{}' lets 'this' escape into storage that "
                    "outlives the object; the object may move later ('this' captured in {}'s "
                    "constructor); declare a 'Lambda' field directly in '{}' or hold the value by "
                    "pointer", { type, ownerType, type });
                break;
            }
            LogErrorMessage("the constructor of '{}' returns the object by value, which would leave "
                "its stored closure pointing at the constructor's temporary ('this' captured in "
                "{}'s constructor); declare a 'Lambda' field directly in '{}' so it is built in "
                "place, or hold the value by pointer", { type, ownerType, type });
            break;
        }
}

void LLVMBackend::MarkNativeCtorResultPassedInPlace(llvm::Value* load)
{
        for (auto it = pendingNativeCtorResults_.begin(); it != pendingNativeCtorResults_.end(); ++it)
            if (static_cast<llvm::Value*>(it->first) == load)
            {
                ThisClosureCopySite site = it->second;
                site.Kind = ThisClosureCopyKind::FreshArgument;
                pendingNativeCtorResults_.erase(it);
                PushThisClosureCopySite(site);
                return;
            }
    }

void LLVMBackend::NoteNativeCtorResultRelocations()
{
        if (pendingNativeCtorResults_.empty()) return;
        enum class Use { None, Store, Argument };
        std::function<Use(llvm::Value*, llvm::Value*, int)> useOf =
            [&](llvm::Value* value, llvm::Value* home, int depth) -> Use {
            for (auto* user : value->users())
            {
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                {
                    if (store->getValueOperand() == value && store->getPointerOperand() != home)
                        return Use::Store;
                }
                else if (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(user))
                {
                    if (insert->getInsertedValueOperand() == value) return Use::Store;
                }
                else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user))
                {
                    if (call->getCalledOperand() != value) return Use::Argument;
                }
                else if ((llvm::isa<llvm::PHINode>(user) || llvm::isa<llvm::SelectInst>(user))
                         && depth < 4)
                {
                    if (Use u = useOf(user, home, depth + 1); u != Use::None) return u;
                }
            }
            return Use::None;
        };
        auto pending = std::move(pendingNativeCtorResults_);
        pendingNativeCtorResults_.clear();
        for (auto& [handle, site] : pending)
        {
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(static_cast<llvm::Value*>(handle));
            if (load == nullptr) continue;
            // Not consumed yet (a flush inside the expression): look again at the next flush.
            if (load->use_empty())
            {
                pendingNativeCtorResults_.emplace_back(handle, site);
                continue;
            }
            const Use use = useOf(load, load->getPointerOperand(), 0);
            if (use == Use::None) continue;
            site.Kind = use == Use::Argument
                ? ThisClosureCopyKind::FreshArgument : ThisClosureCopyKind::FreshStore;
            PushThisClosureCopySite(site);
        }
}

bool LLVMBackend::CtorThisClosureEscapes(const CtorThisClosureState& state) const
{
        if (state.Sources.empty()) return false;
        std::unordered_set<const llvm::Value*> tainted;   // values carrying a source env
        std::unordered_set<const llvm::Value*> memory;    // local slots holding one
        std::vector<const llvm::Value*> values, slots;
        auto taint = [&](const llvm::Value* v) { if (tainted.insert(v).second) values.push_back(v); };
        auto holdIn = [&](const llvm::Value* a) { if (memory.insert(a).second) slots.push_back(a); };
        for (const llvm::Value* source : state.Sources) taint(source);
        auto closureHelper = [&](const llvm::Function* f) {
            if (f == nullptr) return false;
            if (auto it = dataStructures.find("__closure_fat_ptr");
                it != dataStructures.end() && it->second.Destructor == f)
                return true;
            if (auto copies = functionTable.find("copy"); copies != functionTable.end())
                for (const auto& symbol : copies->second)
                    if (symbol.Function == f && symbol.UniqueName == "__closure_fat_ptr.copy") return true;
            for (const char* helperName : { "__closure_env_alloc", "__closure_env_new",
                                             "__closure_env_clone", "__closure_env_free" })
                if (auto helpers = functionTable.find(helperName); helpers != functionTable.end())
                    for (const auto& symbol : helpers->second)
                        if (symbol.Function == f) return true;
            return module->getFunction("__closure_env_move") == f;
        };
        // Base object of an address: through GEPs, casts and the env pointer's low-bit tag.
        auto baseOf = [](const llvm::Value* v) {
            for (int i = 0; i < 64 && v != nullptr; i++)
            {
                if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(v)) { v = gep->getPointerOperand(); continue; }
                auto* op = llvm::dyn_cast<llvm::Operator>(v);
                if (op == nullptr) break;
                const unsigned code = op->getOpcode();
                if (code == llvm::Instruction::BitCast || code == llvm::Instruction::IntToPtr
                    || code == llvm::Instruction::PtrToInt || code == llvm::Instruction::AddrSpaceCast
                    || code == llvm::Instruction::And || code == llvm::Instruction::Or
                    || code == llvm::Instruction::Add || code == llvm::Instruction::Sub)
                {
                    v = op->getOperand(0);
                    continue;
                }
                break;
            }
            return v;
        };
        // A source closure written to `address`: a local slot or another env now holds it.
        auto storeInto = [&](const llvm::Value* address) {
            const llvm::Value* base = baseOf(address);
            if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(base); alloca != nullptr && base != state.This)
            {
                holdIn(alloca);
                return true;
            }
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(base); call != nullptr
                && closureHelper(call->getCalledFunction()))
            {
                taint(call);
                return true;
            }
            return false;
        };
        while (!values.empty() || !slots.empty())
        {
            if (!values.empty())
            {
                const llvm::Value* v = values.back();
                values.pop_back();
                for (const llvm::User* user : v->users())
                {
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    {
                        if (store->getValueOperand() == v && !storeInto(store->getPointerOperand()))
                            return true;
                    }
                    else if (llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::CmpInst>(user)
                             || llvm::isa<llvm::BranchInst>(user) || llvm::isa<llvm::SwitchInst>(user))
                        continue;
                    else if (llvm::isa<llvm::CastInst>(user) || llvm::isa<llvm::BinaryOperator>(user)
                             || llvm::isa<llvm::GetElementPtrInst>(user)
                             || llvm::isa<llvm::InsertValueInst>(user)
                             || llvm::isa<llvm::ExtractValueInst>(user) || llvm::isa<llvm::PHINode>(user)
                             || llvm::isa<llvm::SelectInst>(user) || llvm::isa<llvm::FreezeInst>(user))
                        taint(user);
                    else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user))
                    {
                        if (call->getCalledOperand() == v) continue;
                        const llvm::Function* callee = call->getCalledFunction();
                        if (callee == nullptr)
                        {
                            // Invoking the closure itself: its code pointer carries the taint too.
                            if (!tainted.count(call->getCalledOperand())) return true;
                            continue;
                        }
                        if (callee->isIntrinsic())
                        {
                            const auto id = callee->getIntrinsicID();
                            if ((id == llvm::Intrinsic::memcpy || id == llvm::Intrinsic::memmove)
                                && call->getArgOperand(1) == v)
                                return true;
                            continue;
                        }
                        if (closureHelper(callee))
                        {
                            if (!call->getType()->isVoidTy()) taint(call);
                            continue;
                        }
                        // The lambda's own invoker gets its env as the last argument.
                        if (state.Family.count(callee) != 0 && call->arg_size() > 0
                            && call->getArgOperand(call->arg_size() - 1) == v)
                            continue;
                        return true;
                    }
                    else
                        return true;
                }
                continue;
            }
            // Every address into a local slot that holds a source closure.
            std::vector<const llvm::Value*> addresses{ slots.back() };
            slots.pop_back();
            std::unordered_set<const llvm::Value*> seen;
            while (!addresses.empty())
            {
                const llvm::Value* p = addresses.back();
                addresses.pop_back();
                if (!seen.insert(p).second) continue;
                for (const llvm::User* user : p->users())
                {
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                        taint(load);
                    else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    {
                        if (store->getValueOperand() == p) return true;
                    }
                    else if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user)
                             || llvm::isa<llvm::AddrSpaceCastInst>(user) || llvm::isa<llvm::PHINode>(user)
                             || llvm::isa<llvm::SelectInst>(user))
                        addresses.push_back(user);
                    else if (llvm::isa<llvm::CmpInst>(user) || llvm::isa<llvm::PtrToIntInst>(user))
                        continue;
                    else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user))
                    {
                        const llvm::Function* callee = call->getCalledFunction();
                        if (callee != nullptr && callee->isIntrinsic())
                        {
                            const auto id = callee->getIntrinsicID();
                            if ((id == llvm::Intrinsic::memcpy || id == llvm::Intrinsic::memmove)
                                && call->getArgOperand(1) == p && !storeInto(call->getArgOperand(0)))
                                return true;
                            continue;
                        }
                        if (closureHelper(callee)) continue;
                        return true;
                    }
                    else
                        return true;
                }
            }
        }
        return false;
}

bool LLVMBackend::CarriesClosure(llvm::Type* type) const
{
        if (type == GetClosureFatPtrType()) return true;
        auto* structType = llvm::dyn_cast<llvm::StructType>(type);
        return structType != nullptr && llvm::any_of(structType->elements(),
            [&](llvm::Type* element) { return CarriesClosure(element); });
}

/*
 * A `move IV` parameter owns only when every call that can reach it passes a box proven owned:
 * a fresh box, an owning temporary or `move` result, or a binding, and in each case nothing but the
 * operand handed on can reach the box after the call. Anything not understood means it does not
 * own (a leak). Greatest fixpoint: parameters start owning and lose it, callers first.
 * `lenient` asks the same of a local binding, whose stores the walk already judged: only an
 * unproven parameter or a box someone keeps disowns it.
 */
struct LLVMBackend::MoveIfaceProof
{
    using Param = std::pair<llvm::Function*, unsigned>;
    using Seen = std::set<const llvm::Value*>;
    LLVMBackend& backend;
    std::set<Param> demanded, borrowed;
    std::map<Param, std::set<Param>> dependents;
    std::vector<Param> work;
    std::vector<llvm::CallBase*> dispatches;
    Param asking{};
    bool lenient = false;

    explicit MoveIfaceProof(LLVMBackend& owner) : backend(owner)
    {
        for (llvm::Function& function : *backend.module)
            for (llvm::BasicBlock& block : function)
                for (llvm::Instruction& inst : block)
                    if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
                        call != nullptr && (call->getMetadata("cflat.iface-dispatch") != nullptr
                            || call->getMetadata("cflat.iface-dispatch-sret") != nullptr))
                        dispatches.push_back(call);
    }

    bool Owns(llvm::Function* function, unsigned k)
    {
        const Param param{ function, k };
        if (demanded.insert(param).second) work.push_back(param);
        if (asking.first != nullptr) dependents[param].insert(asking);
        return borrowed.count(param) == 0;
    }

    bool Argument(llvm::CallBase* call, unsigned k)
    {
        Seen seen;
        return k < call->arg_size() && Value(call->getArgOperand(k), &call->getArgOperandUse(k), seen);
    }

    bool CallersProven(llvm::Function* function, unsigned k)
    {
        // Exports and externals have callers this module cannot see.
        if (!function->hasLocalLinkage()) return false;
        bool inVtable = false;
        std::vector<llvm::User*> users(function->user_begin(), function->user_end());
        Seen visited;
        while (!users.empty())
        {
            llvm::User* user = users.back();
            users.pop_back();
            if (!visited.insert(user).second) continue;
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(user))
            {
                if (!global->getName().ends_with("_vtable")) return false;
                inVtable = true;
            }
            else if (llvm::isa<llvm::Constant>(user) || llvm::isa<llvm::InsertValueInst>(user))
                users.insert(users.end(), user->user_begin(), user->user_end());
            else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                // A function value in a local: its calls are the callers, if it never leaves.
                auto* local = llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand());
                if (local == nullptr || store->getValueOperand() == local || !LocalCallsProven(local, k))
                    return false;
            }
            else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                     call != nullptr && call->getCalledOperand() == function
                     && llvm::none_of(call->args(), [&](const llvm::Use& arg) { return arg == function; }))
            {
                if (!Argument(call, k)) return false;
            }
            else return false;   // the address is taken: a function value can call it with anything
        }
        if (!inVtable) return true;
        for (llvm::CallBase* call : dispatches)
        {
            bool reaches = false;
            backend.ForEachCallee(call, k, [&](llvm::Function* callee) {
                reaches = reaches || callee == nullptr || callee == function; });
            if (reaches && call->arg_size() == function->arg_size() && !Argument(call, k)) return false;
        }
        return true;
    }

    bool LocalCallsProven(llvm::AllocaInst* local, unsigned k)
    {
        auto reads = [&](auto&& self, llvm::Value* value) -> bool {
            for (llvm::Use& use : value->uses())
            {
                llvm::User* user = use.getUser();
                auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                auto* part = llvm::dyn_cast<llvm::ExtractValueInst>(user);
                if (llvm::isa<llvm::ICmpInst>(user) || (part != nullptr && part->getIndices()[0] != 0))
                    continue;   // a null test, or the environment
                if (part != nullptr ? !self(self, part)
                        : call == nullptr || !call->isCallee(&use) || !Argument(call, k))
                    return false;
            }
            return true;
        };
        for (llvm::User* user : local->users())
        {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                if (!reads(reads, load)) return false;
            }
            else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user))
            {
                const llvm::Function* callee = call->getCalledFunction();
                if (callee == nullptr || !callee->getName().starts_with("__closure_fat_ptr.dtor"))
                    return false;
            }
            else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                     store == nullptr || store->getPointerOperand() != local)
                return false;
        }
        return true;
    }

    // The value is a box its holder may free; `handed` is the operand passing it on, null for a store.
    bool Value(llvm::Value* value, const llvm::Use* handed, Seen& seen)
    {
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(value)) return lenient || constant->isNullValue();
        if (!seen.insert(value).second) return true;
        // A borrowed parameter is never proven; a `move` one is when all its callers are.
        if (auto* argument = llvm::dyn_cast<llvm::Argument>(value))
            return IsMoveParam(argument) && Owns(argument->getParent(), argument->getArgNo());
        auto* inst = llvm::cast<llvm::Instruction>(value);
        if (backend.IsCoreUniqueReleaseResult(inst)) return true;
        // Moved or consumed out of a field, element or global: owned as `move C*` owns it.
        if (inst->getMetadata(kTakenPointerMD) != nullptr) return true;
        // A fresh `new` stored into a binding (`A* x = new A`) is the owner a moved slot hands on.
        if (backend.IsRawNewResult(inst)) return !KeptByConstructor(inst);
        for (auto* insert = llvm::dyn_cast<llvm::InsertValueInst>(value); insert != nullptr;
             insert = llvm::dyn_cast<llvm::InsertValueInst>(insert->getAggregateOperand()))
            if (insert->getNumIndices() == 1 && insert->getIndices()[0] == 1)
            {
                // A fresh object, or the object of a box that is itself proven (`i as IBase`).
                llvm::Value* object = insert->getInsertedValueOperand();
                if (backend.IsRawNewResult(object)) return !KeptByConstructor(object);
                auto* taken = llvm::dyn_cast<llvm::ExtractValueInst>(object);
                if (taken != nullptr) return Value(taken->getAggregateOperand(), handed, seen);
                // A slot the hand-over empties right after the load: its stores are the whole proof.
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(object);
                    load != nullptr && llvm::isa<llvm::AllocaInst>(load->getPointerOperand())
                    && MovedOut(load))
                    return Slot(llvm::cast<llvm::AllocaInst>(load->getPointerOperand()), nullptr, seen);
                // Otherwise the box holds a pointer the way `move C*` does: proven by its slot or call.
                return Value(object, handed, seen);
            }
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(value))
        {
            if (IsRebox(call)) return Value(call->getArgOperand(0), handed, seen);
            bool proven = true, any = false;
            backend.ForEachCallee(call, 0, [&](llvm::Function* callee) {
                any = true;
                proven = proven && Returns(callee, call, seen); });
            return proven && (any || lenient);
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            auto* slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
            // A moved-out pointer (a `?:` arm) hands over as `move C*` does; a box keeps its view walk.
            const bool moved = slot != nullptr && load->getType()->isPointerTy() && MovedOut(load);
            return slot != nullptr ? Slot(slot, moved ? nullptr : handed, seen) : lenient;
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            return llvm::all_of(phi->incoming_values(),
                [&](llvm::Value* arm) { return Value(arm, handed, seen); });
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return Value(select->getTrueValue(), handed, seen)
                && Value(select->getFalseValue(), handed, seen);
        return lenient;
    }

    // A constructor that stores `this` away leaves a second holder of the new object.
    bool KeptByConstructor(llvm::Value* object)
    {
        return llvm::any_of(object->users(), [&](llvm::User* user) {
            auto* call = llvm::dyn_cast<llvm::CallBase>(user);
            return call != nullptr && call->arg_size() > 0 && call->getArgOperand(0) == object
                && call->paramHasAttr(0, llvm::Attribute::StructRet)
                && backend.MoveIfaceCalleeMayKeep(call, 0); });
    }

    bool IsMoveParam(const llvm::Argument* argument) const
    {
        const llvm::Function* function = argument->getParent();
        const FunctionSymbol* symbol = backend.FindSymbolForFunction(function);
        // A constructor's sret slot is an LLVM argument, not a declared parameter.
        const unsigned hidden = function->hasStructRetAttr() ? 1 : 0;
        const unsigned index = argument->getArgNo() - hidden;
        return symbol != nullptr && argument->getArgNo() >= hidden && index < symbol->Parameters.size()
            && symbol->Parameters[index].IsMove;
    }

    // `return x;` of a borrowed parameter that nothing else reads.
    llvm::Argument* BorrowPassed(llvm::Value* value) const
    {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        llvm::Argument* argument = load != nullptr ? ReturnedParameter(load) : nullptr;
        if (argument == nullptr || IsMoveParam(argument)) return nullptr;
        for (llvm::User* user : load->getPointerOperand()->users())
            if (auto* read = llvm::dyn_cast<llvm::LoadInst>(user);
                read != nullptr && llvm::any_of(read->users(),
                    [](llvm::User* use) { return !llvm::isa<llvm::ReturnInst>(use); }))
                return nullptr;
        return argument;
    }

    static bool IsRebox(const llvm::CallBase* call)
    {
        const llvm::Function* callee = call->getCalledFunction();
        return callee != nullptr && callee->getName().starts_with(kInterfaceReboxPrefix);
    }

    // Each returned value must be proven; a borrowed parameter handed back needs a temporary there.
    bool Returns(llvm::Function* callee, llvm::CallBase* call, Seen& seen)
    {
        const FunctionSymbol* symbol = callee == nullptr || callee->isDeclaration()
            ? nullptr : backend.FindSymbolForFunction(callee);
        if (symbol == nullptr || symbol->IsCxx || symbol->External) return lenient;
        // For a binding, only a `move` callee can hand a parameter's box on.
        if (lenient && !symbol->ReturnType.IsMove && !symbol->ReturnType.IsUnique) return true;
        llvm::Argument* passed = nullptr;
        for (llvm::BasicBlock& block : *callee)
        {
            auto* ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
            if (ret == nullptr) continue;
            llvm::Value* value = ret->getReturnValue();
            if (value == nullptr) return false;
            llvm::Argument* argument = lenient ? nullptr : BorrowPassed(value);
            if (argument != nullptr)
            {
                if (passed != nullptr && passed != argument) return false;
                passed = argument;
            }
            else if (!Value(value, &ret->getOperandUse(0), seen)) return false;
        }
        if (passed == nullptr) return true;
        if (passed->getArgNo() >= call->arg_size()) return false;
        llvm::Value* temp = call->getArgOperand(passed->getArgNo());
        return !llvm::isa<llvm::LoadInst>(temp) && Value(temp, nullptr, seen);
    }

    // Every box the slot can hold is owned, and at a hand-on nothing else reaches it afterwards.
    bool Slot(llvm::AllocaInst* slot, const llvm::Use* handed, Seen& seen)
    {
        std::vector<llvm::LoadInst*> loads;
        for (llvm::User* user : slot->users())
        {
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                loads.push_back(load);
            else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                     store != nullptr && store->getPointerOperand() == slot)
            {
                if (!Stored(store, slot, handed, seen)) return false;
            }
            else if (auto* select = llvm::dyn_cast<llvm::StoreInst>(user);
                     select != nullptr && IsMoveSourceSlot(select->getPointerOperand()))
                continue;   // a `?:` arm names this slot only to empty it
            else if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user))
            {
                for (llvm::User* use : field->users())
                    if (auto* read = llvm::dyn_cast<llvm::LoadInst>(use))
                        loads.push_back(read);   // the receiver of a method call
                    else if (auto* write = llvm::dyn_cast<llvm::StoreInst>(use);
                             !lenient && (write == nullptr || write->getPointerOperand() != field
                                 || !NullOrSame(write->getValueOperand(), slot)))
                        return false;
            }
            else if (!lenient) return false;   // the slot's address leaves
        }
        if (handed == nullptr) return true;
        Seen walked;
        return llvm::none_of(loads, [&](llvm::LoadInst* load) {
            return load->getMetadata("cflat.own-cleanup") == nullptr
                && Reached(load, slot, handed, walked, false); });
    }

    static bool IsMoveSourceSlot(const llvm::Value* pointer)
    {
        auto* holder = llvm::dyn_cast<llvm::AllocaInst>(pointer);
        return holder != nullptr && holder->getMetadata(kMoveSourceSlotMD) != nullptr;
    }

    static bool NullOrSame(llvm::Value* value, llvm::AllocaInst* slot)
    {
        if (auto* constant = llvm::dyn_cast<llvm::Constant>(value)) return constant->isNullValue();
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return NullOrSame(select->getTrueValue(), slot) && NullOrSame(select->getFalseValue(), slot);
        auto* part = llvm::dyn_cast<llvm::ExtractValueInst>(value);
        auto* load = part == nullptr ? nullptr : llvm::dyn_cast<llvm::LoadInst>(part->getAggregateOperand());
        return load != nullptr && load->getPointerOperand() == slot;
    }

    // The store's source slot is emptied right after: `move x`, not a copy.
    static bool MovedOut(llvm::LoadInst* load)
    {
        llvm::Value* slot = load->getPointerOperand();
        for (llvm::Instruction* next = load->getNextNode(); next != nullptr; next = next->getNextNode())
            if (auto* again = llvm::dyn_cast<llvm::LoadInst>(next);
                again != nullptr && again->getPointerOperand() == slot)
                return false;   // read again first, so this load was a copy
            else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(next))
                if (auto* constant = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
                    constant != nullptr && constant->isNullValue()
                    && llvm::getUnderlyingObject(store->getPointerOperand()) == slot)
                    return true;
        return false;
    }

    bool Stored(llvm::StoreInst* store, llvm::AllocaInst* slot, const llvm::Use* handed, Seen& seen)
    {
        llvm::Value* value = store->getValueOperand();
        llvm::Value* root = value;
        while (auto* call = llvm::dyn_cast<llvm::CallBase>(root))
        {
            if (!IsRebox(call)) break;
            root = call->getArgOperand(0);
        }
        auto* load = llvm::dyn_cast<llvm::LoadInst>(root);
        if (load != nullptr && load->getPointerOperand() == slot) return true;   // `x = x`
        // A named local holding another slot's box is a copy, whatever it was copied from.
        if (!lenient && load != nullptr && slot->hasName()
            && llvm::isa<llvm::AllocaInst>(load->getPointerOperand()) && !MovedOut(load))
            return false;
        return Value(value, handed, seen);
    }

    // Can control pass `from` and then `to`? Unbounded: llvm's walk gives up after 32 blocks.
    static bool Reaches(const llvm::Instruction* from, const llvm::Instruction* to)
    {
        if (from->getParent() == to->getParent() && from->comesBefore(to)) return true;
        std::set<const llvm::BasicBlock*> seen;
        std::vector<const llvm::BasicBlock*> next(llvm::succ_begin(from->getParent()),
            llvm::succ_end(from->getParent()));
        while (!next.empty())
        {
            const llvm::BasicBlock* block = next.back();
            next.pop_back();
            if (block == to->getParent()) return true;
            if (seen.insert(block).second)
                next.insert(next.end(), llvm::succ_begin(block), llvm::succ_end(block));
        }
        return false;
    }

    // Can a value of this type point into the box? A string owns or copies its characters.
    bool Carries(llvm::Type* type) const
    {
        if (type->isPointerTy()) return true;
        if (auto* array = llvm::dyn_cast<llvm::ArrayType>(type)) return Carries(array->getElementType());
        auto* record = llvm::dyn_cast<llvm::StructType>(type);
        return record != nullptr && record != llvm::StructType::getTypeByName(*backend.context, "string")
            && llvm::any_of(record->elements(), [&](llvm::Type* part) { return Carries(part); });
    }

    /*
     * The one question: can anything besides `handed` still reach the box after its call? `value`
     * is the box or points at it; `source` is the slot handing it on. `derived` is a result a call
     * took out of the box, where any use after the call counts.
     */
    bool Reached(llvm::Value* value, llvm::AllocaInst* source, const llvm::Use* handed, Seen& walked,
        bool derived)
    {
        if (!walked.insert(value).second) return false;
        auto* sink = llvm::cast<llvm::Instruction>(handed->getUser());
        for (llvm::Use& use : value->uses())
        {
            auto* user = llvm::cast<llvm::Instruction>(use.getUser());
            if (&use == handed || llvm::isa<llvm::ICmpInst>(user)) continue;
            if (user == sink) return true;   // a second operand of the same call
            if (derived && Reaches(sink, user)) return true;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                if (derived && Carries(load->getType()) && Reached(load, source, handed, walked, true))
                    return true;
            }
            else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(user))
            {
                // Element 0 of an interface is its vtable.
                if (Carries(extract->getType()) && (derived || extract->getIndices()[0] == 1)
                    && Reached(extract, source, handed, walked, derived))
                    return true;
            }
            else if (llvm::isa<llvm::InsertValueInst>(user) || llvm::isa<llvm::PHINode>(user)
                     || llvm::isa<llvm::SelectInst>(user) || llvm::isa<llvm::GetElementPtrInst>(user))
            {
                if (Reached(user, source, handed, walked, derived)) return true;
            }
            else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
            {
                if (use.getOperandNo() != 0) continue;   // a write into the object
                auto* holder = llvm::dyn_cast<llvm::AllocaInst>(
                    llvm::getUnderlyingObject(store->getPointerOperand()));
                if (holder == nullptr) return true;
                auto* moved = llvm::dyn_cast<llvm::LoadInst>(value);
                if (holder == source || (moved != nullptr && MovedOut(moved))) continue;
                if (HolderReaches(holder, nullptr, source, handed, walked, derived)) return true;
            }
            else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user))
            {
                if (call->getCalledOperand() == value) continue;
                if (IsRebox(call))
                {
                    if (Reached(call, source, handed, walked, derived)) return true;
                }
                else if (backend.MoveIfaceCalleeMayKeep(call, call->getArgOperandNo(&use))
                         || ResultReaches(call, source, handed, walked))
                    return true;
            }
            else if (!llvm::isa<llvm::ReturnInst>(user) || Reaches(sink, user))
                return true;
        }
        return false;
    }

    // What a call taking the box hands back may point into it.
    bool ResultReaches(llvm::CallBase* call, llvm::AllocaInst* source, const llvm::Use* handed, Seen& walked)
    {
        if (call->getMetadata("cflat.iface-dispatch-sret") != nullptr
            || call->paramHasAttr(0, llvm::Attribute::StructRet))
        {
            auto* holder = llvm::dyn_cast<llvm::AllocaInst>(call->getArgOperand(0));
            return holder == nullptr || HolderReaches(holder, call, source, handed, walked, true);
        }
        return Carries(call->getType()) && Reached(call, source, handed, walked, true);
    }

    bool HolderReaches(llvm::AllocaInst* holder, const llvm::Instruction* producer, llvm::AllocaInst* source,
        const llvm::Use* handed, Seen& walked, bool derived)
    {
        auto* sink = llvm::cast<llvm::Instruction>(handed->getUser());
        std::vector<llvm::User*> users(holder->user_begin(), holder->user_end());
        while (!users.empty())
        {
            llvm::User* user = users.back();
            users.pop_back();
            if (auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(user))
                users.insert(users.end(), field->user_begin(), field->user_end());
            else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
            {
                // A load that only feeds the operand is the hand-on itself (loops reach it again).
                if (!(load->hasOneUse() && &*load->use_begin() == handed) && Reaches(sink, load))
                    return true;
                if (Reached(load, source, handed, walked, derived)) return true;
            }
            else if (!llvm::isa<llvm::StoreInst>(user) && user != producer)
                return true;
        }
        return false;
    }

    // A binding slot stops owning when what was stored into it is not its own.
    bool Tainted(llvm::AllocaInst* slot)
    {
        lenient = true;
        const bool tainted = llvm::any_of(slot->users(), [&](llvm::User* user) {
            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getPointerOperand() != slot
                || llvm::isa<llvm::Argument>(store->getValueOperand()))
                return false;
            Seen seen;
            return !Value(store->getValueOperand(), nullptr, seen); });
        lenient = false;
        return tainted;
    }

    static llvm::Argument* ParamOf(llvm::AllocaInst* slot)
    {
        for (llvm::User* user : slot->users())
            if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                store != nullptr && store->getPointerOperand() == slot)
                if (auto* argument = llvm::dyn_cast<llvm::Argument>(store->getValueOperand()))
                    return argument;
        return nullptr;
    }

    void DisownUnproven(const std::map<llvm::Function*,
        std::vector<std::pair<llvm::AllocaInst*, llvm::AllocaInst*>>>& owners)
    {
        for (const auto& [function, held] : owners)
            for (const auto& [slot, flag] : held)
                if (llvm::Argument* argument = ParamOf(slot)) Owns(function, argument->getArgNo());
        std::vector<std::pair<llvm::AllocaInst*, llvm::AllocaInst*>> tainted;
        do
        {
            // A parameter is asked again only when one it relied on turns out not to own.
            while (!work.empty())
            {
                const Param param = work.back();
                work.pop_back();
                if (borrowed.count(param)) continue;
                asking = param;
                if (!CallersProven(param.first, param.second))
                {
                    borrowed.insert(param);
                    work.insert(work.end(), dependents[param].begin(), dependents[param].end());
                }
                asking = {};
            }
            // Bindings ask last, and may name a parameter not seen yet.
            tainted.clear();
            for (const auto& [function, held] : owners)
                for (const auto& owner : held)
                    if (Tainted(owner.first)) tainted.push_back(owner);
        } while (!work.empty());

        auto* no = llvm::ConstantInt::getFalse(*backend.context);
        for (const auto& [slot, flag] : tainted)
            for (llvm::User* user : flag->users())
                if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                    store->setOperand(0, no);
        // The entry store alone: a later rebind of the parameter owns its new box.
        for (const auto& [function, held] : owners)
            for (const auto& [slot, flag] : held)
                if (llvm::Argument* argument = ParamOf(slot);
                    argument != nullptr && borrowed.count({ function, argument->getArgNo() }))
                    llvm::cast<llvm::StoreInst>(flag->getNextNode())->setOperand(0, no);
        RestorePlainOwners();
    }

    // The walk cleared a plain owner at the call; give the box back when no callee there owns it.
    void RestorePlainOwners()
    {
        for (const auto& [cleared, handed] : backend.moveIfacePlainNulls_)
        {
            auto* store = llvm::dyn_cast_or_null<llvm::StoreInst>(static_cast<llvm::Value*>(cleared));
            auto* box = static_cast<llvm::Value*>(handed);
            if (store == nullptr || box == nullptr) continue;
            bool taken = false, passed = false;
            for (llvm::Use& use : box->uses())
            {
                auto* call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
                if (call == nullptr)
                {
                    taken = taken || llvm::isa<llvm::StoreInst>(use.getUser());
                    continue;
                }
                const unsigned k = call->getArgOperandNo(&use);
                passed = true;
                backend.ForEachCallee(call, k, [&](llvm::Function* callee) {
                    taken = taken || callee == nullptr || borrowed.count({ callee, k }) == 0; });
            }
            if (passed && !taken) store->eraseFromParent();
        }
    }
};

void LLVMBackend::NoteTakenPointer(const llvm::Value* place, llvm::Value* taken)
{
        // A whole local is proven from its stores instead, which tells a borrow apart.
        if (place == nullptr || llvm::isa<llvm::AllocaInst>(place)) return;
        // A lambda's capture slot keeps its copy for the next call, so a load of one never hands over.
        for (const llvm::Value* part = place; auto* field = llvm::dyn_cast<llvm::GetElementPtrInst>(part);
             part = field->getPointerOperand())
            if (field->getMetadata(kCaptureSlotMD) != nullptr) return;
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(taken);
        if (load != nullptr && load->getType()->isPointerTy() && load->getPointerOperand() == place)
            load->setMetadata(kTakenPointerMD, llvm::MDNode::get(*context, {}));
}

/*
 * Marks the loads a call really hands over: those inside each moved argument's own operand.
 * Call before the sources are nulled. Another load of the same place stays a plain copy.
 */
void LLVMBackend::NoteTakenBoxes(const std::vector<NamedVariable>& args,
                                 const std::vector<llvm::Value*>& operands)
{
        for (size_t i = 0; i < args.size() && i < operands.size(); ++i)
        {
            const NamedVariable& arg = args[i];
            if (!arg.IsExplicitMove && arg.ConditionalMoveSources.empty()) continue;
            std::vector<llvm::Value*> work{ operands[i] };
            llvm::SmallPtrSet<llvm::Value*, 8> seen;
            while (!work.empty())
            {
                llvm::Value* value = work.back();
                work.pop_back();
                if (value == nullptr || !seen.insert(value).second) continue;
                if (auto* box = llvm::dyn_cast<llvm::InsertValueInst>(value))
                {
                    work.push_back(box->getInsertedValueOperand());
                    work.push_back(box->getAggregateOperand());
                }
                else if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                    for (llvm::Value* incoming : phi->incoming_values()) work.push_back(incoming);
                else if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                {
                    work.push_back(select->getTrueValue());
                    work.push_back(select->getFalseValue());
                }
                else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                {
                    // An implicit pass or an implicit arm stays unproven.
                    const llvm::Value* place = load->getPointerOperand();
                    bool moved = arg.IsExplicitMove && arg.Storage == place;
                    for (const auto& source : arg.ConditionalMoveSources)
                        moved = moved || ((source.IsExplicitMove || arg.IsExplicitMove)
                            && !source.BorrowedPointer && source.Storage == place
                            && source.ArmBlock == load->getParent());
                    if (moved) NoteTakenPointer(place, load);
                }
            }
        }
}

void LLVMBackend::NoteMoveIfaceDowncast(llvm::Value* pointer)
{
        if (llvm::isa_and_nonnull<llvm::Instruction>(pointer) && pointer->getType()->isPointerTy()
            && !DeclaredMoveInterfaceBindings().empty())
            moveIfaceEscapes_.push_back({ llvm::WeakTrackingVH(pointer), -1 });
}

void LLVMBackend::NoteMoveIfaceCall(llvm::Value* result)
{
        auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(result);
        if (call == nullptr) return;
        const bool dispatch = call->getMetadata("cflat.iface-dispatch") != nullptr;
        const bool holding = !DeclaredMoveInterfaceBindings().empty();
        for (unsigned k = 0; k < call->arg_size(); ++k)
        {
            llvm::Value* operand = call->getArgOperand(k);
            // The receiver of a dispatch may keep itself.
            if (holding && ((dispatch && k == 0) || operand->getType()->isStructTy()))
                moveIfaceEscapes_.push_back({ llvm::WeakTrackingVH(call), static_cast<int>(k) });
        }
}

void LLVMBackend::ForEachCallee(const llvm::CallBase* call, unsigned argIndex,
        const std::function<void(llvm::Function*)>& visit)
{
        auto* md = call->getMetadata("cflat.iface-dispatch");
        if (md == nullptr) md = call->getMetadata("cflat.iface-dispatch-sret");
        if (md == nullptr || md->getNumOperands() != 3)
        {
            visit(call->getCalledFunction());
            return;
        }
        auto text = [&](unsigned i) {
            auto* s = llvm::dyn_cast<llvm::MDString>(md->getOperand(i));
            return s != nullptr ? s->getString().str() : std::string{};
        };
        const InterfaceMethod* method = FindInterfaceMethod(text(0), text(1),
            std::strtoul(text(2).c_str(), nullptr, 10));
        std::vector<std::string> impls;
        if (method == nullptr || !EnumerateInterfaceImplementors(text(0), impls)) return visit(nullptr);
        for (const std::string& impl : impls)
            visit(LookupInterfaceMethodImpl(impl, *method));
}

bool LLVMBackend::MoveIfaceCalleeMayKeep(const llvm::CallBase* call, unsigned k)
{
        const bool closure = call->getArgOperand(k)->getType() == GetClosureFatPtrType();
        auto keeps = [&](const llvm::Function* fn) {
            if (fn == nullptr || !FunctionBodyIsComplete(fn) || k >= fn->arg_size()) return true;
            return closure ? ClosureParameterMayEscape(fn, k) : ParameterRetainsArgument(fn, k);
        };
        if (k == 0 && call->getMetadata("cflat.iface-dispatch") != nullptr)
            return InterfaceDispatchMayRetainReceiver(call, 0);
        bool kept = false;
        ForEachCallee(call, k, [&](llvm::Function* fn) { kept = kept || keeps(fn); });
        return kept;
}

/*
 * End of module, every body readable: a box that leaves by a path the walk could not see (the raw
 * pointer of a downcast, a callee that keeps a borrowed argument) is no longer freed by its binding.
 */
void LLVMBackend::ResolveDeferredMoveIfaceDisarms()
{
        std::vector<MoveIfaceEscape> escapes;
        escapes.swap(moveIfaceEscapes_);
        std::map<llvm::Function*, std::vector<std::pair<llvm::AllocaInst*, llvm::AllocaInst*>>> owners;
        for (const auto& owner : moveIfaceOwners_)
        {
            auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(static_cast<llvm::Value*>(owner.Slot));
            auto* flag = llvm::dyn_cast_or_null<llvm::AllocaInst>(static_cast<llvm::Value*>(owner.Flag));
            if (slot != nullptr && flag != nullptr && slot->getParent()->isEntryBlock()
                && flag->getParent()->isEntryBlock())
                owners[slot->getFunction()].emplace_back(slot, flag);
        }
        moveIfaceOwners_.clear();
        NoCurrentFunctionScope noCurrent(this);
        // First, while the IR still reads as the walk left it.
        MoveIfaceProof(*this).DisownUnproven(owners);
        moveIfacePlainNulls_.clear();
        // A closure stored outside this frame may run after its captured binding was destroyed.
        for (const auto& [function, held] : owners)
        {
            std::vector<llvm::StoreInst*> kept;
            for (auto& block : *function)
                for (auto& inst : block)
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                        store != nullptr && CarriesClosure(store->getValueOperand()->getType())
                        && !llvm::isa<llvm::Constant>(store->getValueOperand())
                        && !llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(store->getPointerOperand())))
                        kept.push_back(store);
            for (llvm::StoreInst* store : kept)
            {
                llvm::IRBuilder<> at(store);
                EmitDeferredMoveIfaceDisarm(at, store->getValueOperand(), held);
            }
        }
        for (const auto& escape : escapes)
        {
            auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(static_cast<llvm::Value*>(escape.At));
            if (inst == nullptr) continue;
            auto found = owners.find(inst->getFunction());
            if (found == owners.end()) continue;
            llvm::Value* value = inst;
            llvm::IRBuilder<> at(*context);
            if (escape.Operand >= 0)
            {
                auto* call = llvm::cast<llvm::CallBase>(inst);
                const unsigned k = static_cast<unsigned>(escape.Operand);
                if (!MoveIfaceCalleeMayKeep(call, k)) continue;
                value = call->getArgOperand(k);
                at.SetInsertPoint(call);
            }
            else
            {
                // Disarmed where it is produced: a `return` of it runs after the binding's cleanup.
                if (!OwningPtrEscapes(inst, 0, true)) continue;
                if (llvm::isa<llvm::PHINode>(inst))
                    at.SetInsertPoint(inst->getParent(), inst->getParent()->getFirstInsertionPt());
                else
                    at.SetInsertPoint(inst->getParent(), std::next(inst->getIterator()));
            }
            EmitDeferredMoveIfaceDisarm(at, value, found->second);
        }
}

void LLVMBackend::EmitDeferredMoveIfaceDisarm(llvm::IRBuilder<>& at, llvm::Value* value,
        const std::vector<std::pair<llvm::AllocaInst*, llvm::AllocaInst*>>& owners)
{
        llvm::Value* data = value;
        llvm::Value* source = value;
        const bool closure = value->getType() == GetClosureFatPtrType();
        if (auto* structType = llvm::dyn_cast<llvm::StructType>(value->getType()))
        {
            if (!closure && structType != GetFatPtrType())
            {
                for (unsigned i = 0; i < structType->getNumElements(); ++i)
                    if (llvm::isa<llvm::StructType>(structType->getElementType(i)))
                        EmitDeferredMoveIfaceDisarm(at, at.CreateExtractValue(value, { i }), owners);
                return;
            }
            data = at.CreateExtractValue(value, { 1u });
        }
        else if (auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(value))
            source = extract->getAggregateOperand();
        if (!data->getType()->isPointerTy()) return;
        // A direct read of one binding's slot names that binding alone.
        const llvm::Value* readSlot = nullptr;
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(source); load != nullptr && !closure)
            readSlot = load->getPointerOperand();
        const bool direct = std::any_of(owners.begin(), owners.end(),
            [&](const auto& owner) { return owner.first == readSlot; });
        for (const auto& [slot, flag] : owners)
        {
            if (direct)
            {
                if (slot == readSlot) at.CreateStore(at.getInt1(false), flag);
                continue;
            }
            DisarmMoveIfaceIfHolding(at, data, slot, flag, closure, GetFatPtrType());
        }
}
