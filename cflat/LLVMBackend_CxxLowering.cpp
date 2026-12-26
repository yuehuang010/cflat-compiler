#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <bit>
#include <cctype>
#include <thread>
#include <fstream>
#include <iterator>
#include <llvm/Support/xxhash.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Utils/Cloning.h>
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
#include <llvm/Support/Process.h>
#include <llvm/Support/JSON.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticHandler.h>
#pragma warning(pop)
#include <antlr4-runtime.h>

#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "CxxSpelling.h"
#include "CppStructName.h"
#include "CxxIncrementalGroup.h"
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include "TypeMangling.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <atomic>
#include <mutex>
#include <chrono>
#include <fstream>
#include <map>
#include <unordered_map>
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

#include "LLVMBackend_CInteropShared.h"

llvm::Value* LLVMBackend::MaterializeCxxDefaultArgument(const cflat_cinterop::RawDefaultArg& def,
                                                        const TypeAndValue& param)
{
        llvm::Type* ty = GetType(param);
        if (ty == nullptr) return nullptr;
        if (def.kind == "nullptr")
            return ty->isPointerTy() ? llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ty))
                                     : nullptr;
        if (def.kind == "bool" && ty->isIntegerTy(1))
            return llvm::ConstantInt::get(ty, def.value != "0");
        if ((def.kind == "int" || def.kind == "enum") && ty->isIntegerTy())
            return llvm::ConstantInt::get(*context, llvm::APInt(ty->getIntegerBitWidth(), def.value, 10));
        if ((def.kind == "float" || def.kind == "double") && ty->isFloatingPointTy())
            return llvm::ConstantFP::get(ty, std::stod(def.value));
        return nullptr;
}

std::string LLVMBackend::CxxRefusalArgumentText(const NamedVariable& argument,
                                                const std::string& name) const
{
        const std::string fallback = name.empty() ? std::string("<argument>") : name;
        antlr4::tree::ParseTree* node = argument.SourceExpressionContext;
        // `move x` shows its operand; the peel follows single-child rules only (shape, never text).
        for (auto* walk = node; walk != nullptr;)
        {
            if (auto* moved = RuleAs<CFlatParser::MoveExpressionContext>(walk))
            {
                node = moved->unaryExpression();
                break;
            }
            auto* rule = TreeAs<antlr4::ParserRuleContext>(walk);
            walk = rule != nullptr && rule->children.size() == 1 ? rule->children[0] : nullptr;
        }
        auto* expression = TreeAs<antlr4::ParserRuleContext>(node);
        if (expression == nullptr || BareIdentifierInExpression(expression) != nullptr) return fallback;
        // The tree's tokens only (comments stay on the hidden channel); any gap becomes one space.
        std::string text;
        size_t previousStop = 0;
        std::function<void(antlr4::tree::ParseTree*)> append = [&](antlr4::tree::ParseTree* child) {
            if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(child))
            {
                auto* token = terminal->getSymbol();
                if (token == nullptr || token->getType() == cflat::kTokenEOF) return;
                if (!text.empty() && token->getStartIndex() > previousStop + 1) text += ' ';
                text += token->getText();
                previousStop = token->getStopIndex();
                return;
            }
            for (auto* grandchild : child->children) append(grandchild);
        };
        append(expression);
        return text.empty() ? fallback : TruncateDiagnosticText(std::move(text), kIfConstConditionTextLimit);
}

bool LLVMBackend::RejectLiteralZeroCxxConstructorFunctionSlotArgs(
        const std::string& typeName, const std::vector<NamedVariable>& args,
        const std::vector<llvm::Value*>& values) const
{
        const CxxClassInfo* info = nullptr;
        bool constructorsChecked = false;
        for (size_t i = 0; i < args.size() && i < values.size(); ++i)
        {
            if (args[i].LiteralIdentity.empty() && !args[i].IsCxxMacroGlobal) continue;
            llvm::Value* source = args[i].Primary != nullptr ? args[i].Primary : values[i];
            if (!IsLiteralZeroIntegerToPointer(source, args[i])) continue;
            // A constructor template may take the zero (clang deduces T = int), so its set stays with clang.
            if (!constructorsChecked)
            {
                // Constructor projection can be partial (e.g. only the one-arg std::function
                // overload was requested); zero needs the complete candidate set for this arity.
                const_cast<LLVMBackend*>(this)->TryBindRefusedCxxMember(
                    typeName, "__ctor", args.size());
                info = GetCxxClassInfoWithConstructors(typeName);
                constructorsChecked = true;
            }
            if (info == nullptr || info->hasCtorTemplate) return false;
            bool hasApplicableCtor = false;
            bool everyCandidateUsesFunctionSlot = true;
            for (const auto& ctor : info->constructors)
            {
                if (ctor.params.empty() || ctor.params.size() < args.size() + 1) continue;
                // Copy / move / deleted / inaccessible ctors never take a literal 0 ([over.best.ics]/4).
                if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
                    || ctor.isCopyCtor || ctor.isMoveCtor)
                    continue;
                bool defaultsPresent = true;
                for (size_t n = args.size() + 1; n < ctor.params.size(); ++n)
                    if (n >= ctor.defaultArgs.size() || ctor.defaultArgs[n].kind.empty())
                        defaultsPresent = false;
                if (!defaultsPresent) continue;
                hasApplicableCtor = true;
                const auto& param = ctor.params[i + 1];
                if (!param.IsFunctionPointer && !IsStdFunctionTypeName(param.TypeName)
                    && !IsStdFunctionSpecialization(param.TypeName))
                {
                    everyCandidateUsesFunctionSlot = false;
                    break;
                }
            }
            if (hasApplicableCtor && everyCandidateUsesFunctionSlot)
            {
                RejectLiteralZeroFunctionSlot(source, args[i]);
                return true;
            }
        }
        return false;
}

/*
 * Copy-at-position for a by-value C++ class lvalue argument whose later sibling may have an effect
 * (DIRORD, from the UNBSNAP postfix path). Builds the owned slot behind an i1 decision and a live
 * flag, registered for unwind; the copy runs at the current insertion point only when the decision
 * is set (FinalizeCxxEarlyCopyArguments). Returns false after LogError or a refused slot.
 */
bool LLVMBackend::EmitCxxEarlyArgumentCopy(NamedVariable& argNV, const std::string& typeName,
                                           bool earlyCopyRequired, bool earlyCopyHeuristic,
                                           bool earlyMove)
{
        auto* backend = this;
        if (earlyMove && backend->IsCxxTriviallyCopyableRecord(typeName)) return true;
        if (!backend->IsCxxTriviallyCopyableRecord(typeName))
                {
                    // No move constructor declared: `std::move(x)` selects the copy constructor, as clang
                    // does. A deleted `T(T&&)` still wins overload resolution, so it takes no early slot.
                    const auto* moveCtor = earlyMove ? backend->FindCxxMoveCtor(typeName) : nullptr;
                    if (earlyMove && moveCtor == nullptr)
                        if (const auto* info = backend->GetCxxClassInfo(typeName); info != nullptr && info->hasDeletedMoveCtor)
                            return true;
                    const bool useMoveCtor = moveCtor != nullptr;
                    const auto* copyCtor = useMoveCtor ? moveCtor : backend->FindCxxCopyCtor(typeName);
                    auto* builder = backend->builder.get();
                    auto* objectType = backend->GetType(LLVMBackend::TypeAndValue{ .TypeName = typeName });
                    if (copyCtor != nullptr && !copyCtor->isDeleted && objectType != nullptr)
                    {
                        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                            backend->AllocaAtEntry(objectType, nullptr, "cxx.arg.early.copy"));
                        auto* decide = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                            backend->AllocaAtEntry(builder->getInt1Ty(), nullptr, "cxx.arg.early.decide"));
                        auto* live = backend->AllocaAtEntry(builder->getInt1Ty(), nullptr, "cxx.arg.early.live");
                        if (slot == nullptr || decide == nullptr || live == nullptr)
                        {
                            return false;
                        }
                        llvm::StoreInst* decision = nullptr;
                        {
                            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                            builder->SetInsertPoint(decide->getParent(), std::next(decide->getIterator()));
                            decision = builder->CreateStore(builder->getInt1(false), decide);
                        }
                        llvm::BranchInst* copyBranch = nullptr;
                        // Copies `source` into the slot when the decision is set, then jumps to `resume`.
                        auto emitCopy = [&](llvm::Value* source, llvm::BasicBlock* resume) {
                            builder->CreateStore(builder->getInt1(false), live);
                            auto* copyBlock = backend->CreateBasicBlock("cxx.arg.early.copy.do");
                            copyBranch = builder->CreateCondBr(
                                builder->CreateLoad(builder->getInt1Ty(), decide, "cxx.arg.early.copy.now"),
                                copyBlock, resume);
                            backend->SwitchToBlock(copyBlock);
                            if (!backend->EmitCxxCopyOrMoveConstruct(typeName, slot, source, useMoveCtor,
                                                                     "argument"))
                                return false;
                            builder->CreateStore(builder->getInt1(true), live);
                            backend->CreateJump(resume);
                            return true;
                        };
                        /*
                         * A `c ? default : x` join whose default arm is an owned temp: clang
                         * builds the parameter from the default arm directly, so only the
                         * lvalue arms copy, each on its own edge, and the parameter is a join
                         * of owned slots (the by-value path elides into either).
                         */
                        auto isOwnedSlot = [&](llvm::Value* value) {
                            auto* a = llvm::dyn_cast_or_null<llvm::AllocaInst>(value);
                            return a != nullptr && a->getAllocatedType() == objectType
                                && std::any_of(backend->pendingOwnedStructTemps.begin(),
                                    backend->pendingOwnedStructTemps.end(),
                                    [&](const auto& e) { return e.Alloca == a; });
                        };
                        auto* join = llvm::dyn_cast<llvm::PHINode>(argNV.Storage);
                        // The default object of a `p?.c` is no parameter object: that place is copied as a whole.
                        bool splitJoin = join != nullptr && join->getType()->isPointerTy()
                            && !IsNullConditionalPlace(join);
                        if (splitJoin)
                        {
                            bool anyOwned = false;
                            for (unsigned in = 0; in < join->getNumIncomingValues(); ++in)
                            {
                                anyOwned = anyOwned || isOwnedSlot(join->getIncomingValue(in));
                                auto* pred = join->getIncomingBlock(in);
                                auto* terminator = pred->getTerminatorOrNull();
                                splitJoin = splitJoin && terminator != nullptr
                                    && llvm::isa<llvm::BranchInst>(terminator);
                            }
                            splitJoin = splitJoin && anyOwned;
                        }
                        if (splitJoin)
                        {
                            auto* current = builder->GetInsertBlock();
                            auto* joinBlock = join->getParent();
                            std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming;
                            incoming.reserve(incoming.size() + join->getNumIncomingValues());
                            for (unsigned in = 0; in < join->getNumIncomingValues(); ++in)
                                incoming.emplace_back(join->getIncomingValue(in), join->getIncomingBlock(in));
                            std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> exactIncoming;
                            for (const auto& [value, pred] : incoming)
                            {
                                auto* edge = backend->CreateBasicBlock("cxx.arg.early.edge");
                                pred->getTerminator()->replaceSuccessorWith(joinBlock, edge);
                                backend->SwitchToBlock(edge);
                                llvm::BasicBlock* last = edge;
                                if (isOwnedSlot(value))
                                {
                                    builder->CreateStore(builder->getInt1(false), live);
                                    exactIncoming.emplace_back(value, edge);
                                }
                                else
                                {
                                    auto* merge = backend->CreateBasicBlock("cxx.arg.early.edge.done");
                                    if (!emitCopy(value, merge))
                                    {
                                        return false;
                                    }
                                    backend->SwitchToBlock(merge);
                                    last = merge;
                                    exactIncoming.emplace_back(slot, merge);
                                }
                                builder->CreateBr(joinBlock);
                                joinBlock->replacePhiUsesWith(pred, last);
                            }
                            llvm::PHINode* exact = nullptr;
                            {
                                llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                                builder->SetInsertPoint(joinBlock, joinBlock->getFirstNonPHIIt());
                                exact = builder->CreatePHI(join->getType(),
                                    static_cast<unsigned>(exactIncoming.size()), "cxx.arg.early.join");
                            }
                            for (const auto& [value, block] : exactIncoming) exact->addIncoming(value, block);
                            builder->SetInsertPoint(current);
                            backend->RegisterCxxDefaultTernaryStorageJoin(exact);
                            argNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopyJoin, exact);
                        }
                        else
                        {
                            auto* resumeBlock = backend->CreateBasicBlock("cxx.arg.early.copy.done");
                            if (!emitCopy(argNV.Storage, resumeBlock))
                            {
                                return false;
                            }
                            backend->SwitchToBlock(resumeBlock);
                            if (earlyMove) backend->cxxEarlyMoveBranches_[slot] = copyBranch;
                        }
                        backend->RegisterOwnedStructTemp(slot, typeName, live);
                        argNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopyDecision, decision);
                        argNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopySlot, slot);
                        argNV.CxxEarlyCopyRequiredByLaterWrite = earlyCopyRequired;
                        argNV.CxxEarlyCopyHeuristicByLaterCall = earlyCopyHeuristic;
                    }
                }
        else
                {
                    auto* builder = backend->builder.get();
                    auto* objectType = backend->GetType(LLVMBackend::TypeAndValue{ .TypeName = typeName });
                    auto* slot = objectType != nullptr
                        ? backend->AllocaAtEntry(objectType, nullptr, "cxx.arg.early.copy") : nullptr;
                    auto* decide = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                        backend->AllocaAtEntry(builder->getInt1Ty(), nullptr, "cxx.arg.early.decide"));
                    if (slot == nullptr || decide == nullptr)
                    {
                        return false;
                    }
                    llvm::StoreInst* decision = nullptr;
                    {
                        llvm::IRBuilderBase::InsertPointGuard guard(*builder);
                        builder->SetInsertPoint(decide->getParent(), std::next(decide->getIterator()));
                        decision = builder->CreateStore(builder->getInt1(false), decide);
                    }
                    const llvm::DataLayout& layout = backend->module->getDataLayout();
                    builder->CreateMemCpy(slot, layout.getABITypeAlign(objectType), argNV.Storage,
                        layout.getABITypeAlign(objectType), layout.getTypeAllocSize(objectType));
                    auto* copyNow = builder->CreateLoad(builder->getInt1Ty(), decide, "cxx.arg.early.copy.now");
                    argNV.Storage = builder->CreateSelect(copyNow, slot, argNV.Storage, "cxx.arg.early.place");
                    argNV.Primary = backend->CreateLoad(objectType, argNV.Storage);
                    argNV.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopyDecision, decision);
                    argNV.CxxEarlyCopyRequiredByLaterWrite = earlyCopyRequired;
                    argNV.CxxEarlyCopyHeuristicByLaterCall = earlyCopyHeuristic;
                }
        return true;
}

/*
 * CXXCALL: the early slot of `move x` was move-constructed as x's own class. When the selected
 * parameter is a base of it or a class converting from it, C++ builds THAT object from the xvalue
 * at the argument's position (`take(move d, bump(d))` moves the base subobject first). The decision
 * branch is pointed at a fresh block that converts into the slot (retyped to the parameter class);
 * the cleanups already emitted for the slot are switched to the parameter's destructor.
 */
bool LLVMBackend::RetargetCxxEarlyMoveSlot(NamedVariable& argument, const TypeAndValue& parameter,
                                           bool allowTemplateClassConversion)
{
        llvm::AllocaInst* slot = argument.RarePtrs.get().CxxEarlyCopySlot;
        if (slot == nullptr || !argument.IsExplicitMove || argument.RarePtrs.get().CxxEarlyCopyJoin != nullptr
            || argument.Storage == nullptr || parameter.Pointer || parameter.IsAlias
            || parameter.IsRvalueRef || !IsCxxRecord(parameter.TypeName))
            return false;
        auto site = cxxEarlyMoveBranches_.find(slot);
        if (site == cxxEarlyMoveBranches_.end()) return false;
        llvm::BranchInst* branch = site->second;
        if (branch == nullptr || !branch->isConditional() || branch->getParent() == nullptr
            || !branch->getSuccessor(1)->phis().empty())
            return false;
        const std::string sourceType = ResolveTypeAlias(argument.TypeAndValue.TypeName);
        const std::string targetType = ResolveTypeAlias(parameter.TypeName);
        // A target with a trivial dtor (user copy ctor or not) has no cleanup: the slot is no owned
        // temp once the converting ctor built it.
        const bool trivialTarget = HasTrivialCxxDtor(targetType);
        if (sourceType == targetType || (!trivialTarget && !IsForeignNontrivialCxxClass(targetType)))
            return false;
        llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = targetType });
        llvm::Function* oldDtor = trivialTarget ? nullptr : GetOrCreateFullDestructor(sourceType);
        llvm::Function* newDtor = trivialTarget ? nullptr : GetOrCreateFullDestructor(targetType);
        if (objectType == nullptr || !objectType->isSized()
            || (!trivialTarget && (oldDtor == nullptr || newDtor == nullptr
                || oldDtor->getFunctionType() != newDtor->getFunctionType())))
            return false;
        auto temp = std::find_if(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
            [&](const PendingOwnedStructTemp& t) { return t.Alloca == slot; });
        if (temp == pendingOwnedStructTemps.end() || temp->LiveFlag == nullptr) return false;
        llvm::Value* live = temp->LiveFlag;
        llvm::Type* sourceObjectType = slot->getAllocatedType();
        const llvm::Align sourceAlign = slot->getAlign();
        llvm::BasicBlock* resume = branch->getSuccessor(1);
        llvm::BasicBlock* copyBlock = branch->getSuccessor(0);
        llvm::BasicBlock* convert = nullptr;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            convert = CreateBasicBlock("cxx.arg.early.convert", branch->getFunction());
            // Linked first: an unwind pad in the block sees only the temps dominating the argument.
            branch->setSuccessor(0, convert);
            builder->SetInsertPoint(convert);
            slot->setAllocatedType(objectType);
            slot->setAlignment(std::max(sourceAlign, module->getDataLayout().getPrefTypeAlign(objectType)));
            NamedVariable source = argument;
            // The argument's own value was loaded after this point: the conversion reads the object.
            source.Primary = nullptr;
            if (source.RarePtrs.engaged()) source.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
            if (source.RarePtrs.engaged()) source.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
            if (!MaterializeImplicitCxxClassArgument(source, parameter, slot, allowTemplateClassConversion))
            {
                if (IsInsertBlockLive()) builder->CreateUnreachable();
                branch->setSuccessor(0, copyBlock);
                slot->setAllocatedType(sourceObjectType);
                slot->setAlignment(sourceAlign);
                return false;
            }
            if (IsInsertBlockLive())
            {
                if (!trivialTarget) builder->CreateStore(builder->getInt1(true), live);
                builder->CreateBr(resume);
            }
        }
        // The original move block is unreachable now; its slot cleanups destroy the parameter class.
        if (trivialTarget)
        {
            // Its live flag stays false (the emitted cleanups never run); the slot is the argument now.
            // A class passed indirectly stays an owned temp, so the call elides into it (no copy).
            if (!IsForeignNontrivialCxxClass(targetType)) UnregisterOwnedStructTemp(slot);
            if (argument.RarePtrs.get().CxxEarlyCopyDecision != nullptr)
                argument.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(true));
            argument.Storage = slot;
            argument.Primary = builder->CreateLoad(objectType, slot);
            argument.IsRvalue = true;
            argument.IsCxxPrvalueTemp = true;
            argument.TypeAndValue.VariableName.clear();
            if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
            if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
            argument.CxxEarlyCopyRequiredByLaterWrite = false;
            argument.CxxEarlyCopyHeuristicByLaterCall = false;
        }
        else
        {
            for (llvm::User* user : slot->users())
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                    call != nullptr && call->getCalledFunction() == oldDtor && call->arg_size() == 1)
                    call->setCalledFunction(newDtor);
        }
        for (PendingOwnedStructTemp& t : pendingOwnedStructTemps)
            if (t.Alloca == slot) t.TypeName = targetType;
        // A base with no move constructor copies the slice: the source is not consumed (as the late path).
        if (IsCxxDerivedToBaseValue(TypeAndValue{ .TypeName = sourceType }, parameter, nullptr)
            && !CxxSliceKeepsMove(targetType))
        {
            argument.IsExplicitMove = false;
            argument.TypeAndValue.IsMove = false;
        }
        argument.TypeAndValue.TypeName = targetType;
        argument.BaseType = objectType;
        cxxEarlyMoveBranches_.erase(site);
        cxxInPlaceConvertedSlots_.insert(slot);
        return true;
}

/*
 * CXXCALL2: an early-moved `move x` whose selected parameter is a scalar reached through x's
 * conversion operator (`takeI(int)` from `move c`): C++ calls the operator on the xvalue at the
 * argument's position, before the later arguments run. The decision branch is pointed at a block
 * that converts into a scalar slot; the class slot is never built (its live flag stays false).
 */
bool LLVMBackend::RetargetCxxEarlyMoveSlotToScalar(NamedVariable& argument, const TypeAndValue& parameter)
{
        llvm::AllocaInst* slot = argument.RarePtrs.get().CxxEarlyCopySlot;
        if (slot == nullptr || !argument.IsExplicitMove || argument.RarePtrs.get().CxxEarlyCopyJoin != nullptr
            || argument.RarePtrs.get().CxxEarlyCopyDecision == nullptr || argument.Storage == nullptr
            || argument.TypeAndValue.Pointer || parameter.Pointer || parameter.IsAlias
            || parameter.IsRvalueRef || parameter.IsCxxRef() || IsCxxRecord(parameter.TypeName))
            return false;
        auto site = cxxEarlyMoveBranches_.find(slot);
        if (site == cxxEarlyMoveBranches_.end()) return false;
        llvm::BranchInst* branch = site->second;
        if (branch == nullptr || !branch->isConditional() || branch->getParent() == nullptr
            || !branch->getSuccessor(1)->phis().empty())
            return false;
        llvm::Type* scalarType = GetType(const_cast<TypeAndValue&>(parameter));
        if (scalarType == nullptr || !(scalarType->isIntegerTy() || scalarType->isFloatingPointTy()))
            return false;
        if (CxxConversionOperatorTo(argument.TypeAndValue.TypeName, parameter, false, nullptr, nullptr,
                                    nullptr, &argument).empty())
            return false;
        llvm::BasicBlock* resume = branch->getSuccessor(1);
        llvm::BasicBlock* copyBlock = branch->getSuccessor(0);
        llvm::AllocaInst* scalarSlot = AllocaAtEntry(scalarType, nullptr, "cxx.arg.early.scalar");
        llvm::BasicBlock* convert = nullptr;
        NamedVariable source = argument;
        {
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            convert = CreateBasicBlock("cxx.arg.early.convert", branch->getFunction());
            // Linked first: an unwind pad in the block sees only the temps dominating the argument.
            branch->setSuccessor(0, convert);
            builder->SetInsertPoint(convert);
            // The argument's own value was loaded after this point: the operator reads the object.
            source.Primary = builder->CreateLoad(slot->getAllocatedType(), argument.Storage);
            if (source.RarePtrs.engaged()) source.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
            if (source.RarePtrs.engaged()) source.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
            source.IsExplicitMove = false;
            source.TypeAndValue.IsMove = false;
            if (!ApplyCxxConversionOperator(source, parameter, false) || source.Primary == nullptr
                || source.Primary->getType() != scalarType)
            {
                if (IsInsertBlockLive()) builder->CreateUnreachable();
                branch->setSuccessor(0, copyBlock);
                convert->eraseFromParent();
                return false;
            }
            builder->CreateStore(source.Primary, scalarSlot);
            if (IsInsertBlockLive()) builder->CreateBr(resume);
        }
        argument.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(true));
        UnregisterOwnedStructTemp(slot);
        cxxEarlyMoveBranches_.erase(site);
        // `move x` still retires x for CFlat's use-after-move rule, as the late conversion did.
        MarkCxxEarlyMovedSource(argument);
        argument.Primary = builder->CreateLoad(scalarType, scalarSlot);
        argument.Storage = nullptr;
        argument.TypeAndValue = source.TypeAndValue;
        argument.TypeAndValue.VariableName.clear();
        if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
        if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
        argument.CxxEarlyCopyRequiredByLaterWrite = false;
        argument.CxxEarlyCopyHeuristicByLaterCall = false;
        return true;
}

// CXXCALL: the operator operand `move x` takes the early slot made for x before the other operand ran.
void LLVMBackend::TakeCxxOperatorEarlyMove(NamedVariable& operand, llvm::Value* storage)
{
        auto early = storage != nullptr ? cxxOperatorEarlyMoves_.find(storage) : cxxOperatorEarlyMoves_.end();
        if (early == cxxOperatorEarlyMoves_.end()) return;
        operand.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopySlot, early->second.RarePtrs.get().CxxEarlyCopySlot);
        operand.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxEarlyCopyDecision, early->second.RarePtrs.get().CxxEarlyCopyDecision);
        operand.CxxEarlyCopyRequiredByLaterWrite = true;
        cxxOperatorEarlyMoves_.erase(early);
}

void LLVMBackend::MarkCxxEarlyMovedSource(const NamedVariable& argument)
{
        for (const auto& source : argument.ConditionalMoveSources)
        {
            if (!source.IsExplicitMove || source.CallerName.empty()) continue;
            if (!source.MovePathKey.empty())
                MarkVariableFieldMoved(source.CallerName, source.MovePathKey);
            else if (!source.IsElementAccess)
                MarkVariableMoved(source.CallerName, source.PointeeMove);
        }
        if (!argument.ConditionalMoveSources.empty() || argument.IsElementAccess
            || !argument.FieldName.empty() || !argument.OwningStructName.empty())
            return;
        const std::string sourceName = argument.CallerName.empty()
                ? argument.TypeAndValue.VariableName : argument.CallerName.get();
        if (!sourceName.empty()) MarkVariableMoved(sourceName, argument.PointeeMove);
}

void LLVMBackend::FlushCxxEarlyMovedSources()
{
        auto sources = std::move(cxxEarlyMovedSources_);
        cxxEarlyMovedSources_.clear();
        for (const auto& source : sources) MarkCxxEarlyMovedSource(source);
}

/*
 * DIRORD: once the selected callee's parameter categories are known, each early-copy candidate's
 * decision is set. A by-value selection makes its owned slot the argument (an owned prvalue the call
 * elides into); any other selection keeps the original lvalue and the copy never runs.
 */
void LLVMBackend::FinalizeCxxEarlyCopyArguments(std::vector<NamedVariable>& arguments,
                                                const std::vector<bool>& selectedByValue)
{
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            NamedVariable& argument = arguments[i];
            const bool byValue = i < selectedByValue.size() && selectedByValue[i];
            if (argument.RarePtrs.get().CxxEarlyCopyDecision != nullptr)
                argument.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(byValue));
            if (byValue && argument.RarePtrs.get().CxxEarlyCopySlot != nullptr)
            {
                llvm::AllocaInst* slot = argument.RarePtrs.get().CxxEarlyCopySlot;
                argument.Storage = argument.RarePtrs.get().CxxEarlyCopyJoin != nullptr
                    ? static_cast<llvm::Value*>(argument.RarePtrs.get().CxxEarlyCopyJoin) : slot;
                argument.BaseType = slot->getAllocatedType();
                argument.Primary = builder->CreateLoad(slot->getAllocatedType(), argument.Storage);
                argument.IsRvalue = true;
                argument.IsCxxPrvalueTemp = true;
                // An early-moved `move x` is now the moved-into slot itself, not an xvalue of x; x is
                // retired after the call, as the call's move-param transfer would have done.
                if (argument.IsExplicitMove)
                    cxxEarlyMovedSources_.push_back(argument);
                argument.IsExplicitMove = false;
                argument.TypeAndValue.IsMove = false;
                argument.TypeAndValue.VariableName.clear();
            }
            if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
            if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyJoin = nullptr;
            if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
            argument.CxxEarlyCopyRequiredByLaterWrite = false;
            argument.CxxEarlyCopyHeuristicByLaterCall = false;
        }
}

bool LLVMBackend::EmitCxxStructorCall(const std::string& typeName,
                                      const CxxClassInfo::Structor& selected,
                                      llvm::Value* slot,
                                      const std::vector<llvm::Value*>& extraArgs,
                                      const std::vector<NamedVariable>* extraArgVars,
                                      bool assignmentOperator,
                                      llvm::Value* assignmentResultLiveFlag)
{
        if (slot == nullptr) return false;
        const CxxClassInfo::Structor st = selected;
        std::vector<NamedVariable> loweredArgVars;
        std::vector<llvm::Value*> loweredExtraArgs;
        const std::vector<NamedVariable>* callArgVars = extraArgVars;
        const std::vector<llvm::Value*>* callArgs = &extraArgs;
        if (extraArgVars != nullptr)
        {
            loweredArgVars = *extraArgVars;
            loweredExtraArgs = extraArgs;
            if (!assignmentOperator && IsCxxConstructingStructor(typeName, st))
                for (size_t i = 0; i < loweredArgVars.size(); ++i)
                {
                    std::string refusal;
                    CxxCtorOverloadedNameArgument(typeName, loweredArgVars[i], i,
                                                  loweredArgVars.size(), refusal);
                    if (!refusal.empty())
                    {
                        LogError(refusal);
                        return false;
                    }
                }
            // Template and converting constructors take function values through other slot types.
            for (size_t i = 0; i < loweredArgVars.size(); ++i)
                if (i + 1 >= st.params.size() || st.isTemplateSpecialization || !st.params[i + 1].IsThinFnPtr())
                    RefuseUnplannedCallbackConversion(loweredArgVars[i], typeName);
            for (size_t i = 0; i < loweredArgVars.size() && i + 1 < st.params.size(); ++i)
            {
                if (!st.params[i + 1].IsFunctionPointer
                    && !IsStdFunctionTypeName(st.params[i + 1].TypeName)
                    && !IsStdFunctionSpecialization(st.params[i + 1].TypeName))
                    continue;
                if (loweredArgVars[i].Primary != nullptr)
                    RejectLiteralZeroFunctionSlot(loweredArgVars[i].Primary, loweredArgVars[i]);
                if (LowerNonCapturingClosureForCxx(loweredArgVars[i]))
                    loweredExtraArgs[i] = loweredArgVars[i].Primary;
                // A function name passes the overload constructor selection matched, not the one
                // its bare-name lowering picked first.
                NamedVariable& named = loweredArgVars[i];
                if (!named.CallerName.empty() && named.Storage == nullptr
                    && IsNamedFunctionValue(named))
                    if (const FunctionSymbol* sym =
                            NamedFunctionOverloadForFuncPtr(named.CallerName, st.params[i + 1]);
                        sym != nullptr && sym->Function != nullptr)
                    {
                        if (RejectFuncPtrBind(named.CallerName, *sym, &st.params[i + 1], nullptr,
                                              /*aliasFirst*/ false,
                                              /*stopOnAliasResult*/ false))
                            return false;
                        RejectThrowingCxxFunction(*sym, named.CallerName);
                        named.Primary = sym->Function;
                        loweredExtraArgs[i] = sym->Function;
                    }
                // Constructor slots take the same thin entry, or refusal, as a method's.
                const TypeAndValue& param = st.params[i + 1];
                if (!param.IsThinFnPtr() || (param.Pointer && !param.IsAlias && !param.IsRvalueRef))
                    continue;
                RefuseUnplannedCallbackStore(param, loweredExtraArgs[i], nullptr);
                if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(loweredExtraArgs[i]))
                    if (const auto* own = FindSymbolForFunction(fn); own != nullptr && !own->External)
                    {
                        TypeAndValue thin = param;
                        thin.Pointer = thin.IsAlias = thin.IsRvalueRef = false;
                        loweredExtraArgs[i] = MakeThinFnPtrValue(fn, thin);
                    }
            }
            callArgVars = &loweredArgVars;
            callArgs = &loweredExtraArgs;
        }
        ValidateCxxDemandAtUseSite(st.linkageName);
        // Constructing the object installs its vtable, whose deleting destructor needs a usable
        // operator delete. Destroying or assigning one never does, so only construction checks.
        if (const std::string error = ValidateCxxVTableDeleteDemand(typeName);
            !error.empty() && IsCxxConstructingStructor(typeName, st))
            LogError(error);
        AbiRecipe recipe;
        llvm::Function* fn = GetOrCreateCxxStructor(typeName, st, recipe);
        if (fn == nullptr) return false;
        const bool byValueAssignmentResult = assignmentOperator
            && recipe.retSlot.kind == AbiSlot::SRetReturn
            && st.params.size() == 2 && !st.isDefaultCtor && !st.isCopyCtor && !st.isMoveCtor
            && !st.ret.Pointer && !st.ret.ElemPointer && !st.ret.IsAlias && !st.ret.IsRvalueRef
            && ResolveTypeAlias(st.ret.TypeName) == ResolveTypeAlias(typeName);
        llvm::Value* assignmentResultTemp = nullptr;
        if (byValueAssignmentResult)
            assignmentResultTemp = AllocaAtEntry(recipe.retSlot.structTy, nullptr,
                "cxx.assign.result", recipe.retSlot.align);
        std::vector<llvm::Value*> args;
        args.reserve(callArgs->size() + 1);
        args.push_back(slot);                       // 'this'
        for (size_t i = 0; i < callArgs->size(); ++i)
        {
            llvm::Value* a = (*callArgs)[i];
            const TypeAndValue* param = i + 1 < st.params.size() ? &st.params[i + 1] : nullptr;
            if (param != nullptr && a != nullptr && a->getType()->isIntegerTy())
            {
                llvm::Type* paramType = GetType(*param);
                if (paramType != nullptr && paramType->isIntegerTy())
                {
                    const bool sourceUnsigned = callArgVars != nullptr
                        && i < callArgVars->size()
                        && (*callArgVars)[i].TypeAndValue.IsUnsignedInteger() != -1;
                    a = CreateCast(a, paramType, !sourceUnsigned, param->IsUnsignedInteger() != -1);
                }
            }
            // A C++ bool by value takes a pointer value (a CFlat function pointer) as its truth,
            // as the call-argument path does; the raw pointer failed module verification.
            if (param != nullptr && a != nullptr && a->getType()->isPointerTy()
                && !param->Pointer && !param->IsAlias && !param->IsRvalueRef
                && param->TypeName == "bool")
                if (llvm::Type* paramType = GetType(*param); paramType != nullptr && paramType->isIntegerTy(1))
                    a = builder->CreateIsNotNull(a, "ptr.to.bool");
            // A function value bound to a `const bool&` binds a temporary holding its truth (clang's
            // boolean conversion); the raw function address would read the code bytes as the bool.
            if (param != nullptr && a != nullptr && a->getType()->isPointerTy()
                && param->Pointer && param->IsAlias && param->CxxConstRef() && !param->IsRvalueRef
                && !param->ElemPointer && param->TypeName == "bool" && callArgVars != nullptr
                && i < callArgVars->size()
                && ((*callArgVars)[i].TypeAndValue.IsFunctionPointer
                    || llvm::isa_and_nonnull<llvm::Function>((*callArgVars)[i].Primary)))
            {
                llvm::AllocaInst* truthSlot = CreateAlloca(llvm::Type::getInt1Ty(*context));
                builder->CreateStore(builder->CreateIsNotNull(a, "ptr.to.bool"), truthSlot);
                a = truthSlot;
            }
            // Pointer -> integer needs an explicit cast everywhere (ruling 2026-09-26). A function
            // or pointer value into a by-value C++ integer parameter is refused; the null stand-in
            // keeps the module verifiable so the refusal is the only diagnostic.
            if (param != nullptr && a != nullptr && a->getType()->isPointerTy()
                && !param->Pointer && !param->IsAlias && !param->IsRvalueRef
                && param->TypeName != "bool")
                if (llvm::Type* paramType = GetType(*param);
                    paramType != nullptr && paramType->isIntegerTy())
                {
                    LogError(std::format("no matching conversion to parameter {} ('{}') of C++ "
                        "constructor '{}': a function or pointer value cannot convert to an integer "
                        "(pointer -> integer needs an explicit cast)",
                        i + 1, param->TypeName, DisplayCxxClassName(typeName)));
                    a = llvm::Constant::getNullValue(paramType);
                }
            if (callArgVars != nullptr && i < callArgVars->size() && param != nullptr)
            {
                const NamedVariable& source = (*callArgVars)[i];
                if (param->IsCxxRefToPointer && !param->CxxConstRef() && !param->IsRvalueRef
                    && source.IsCxxConstPointerSlot())
                    LogError("cannot pass C++ const pointer argument");
                if (param->IsCxxRefToPointer && source.TypeAndValue.Pointer
                    && source.Storage != nullptr && source.BaseType == GetType(*param)
                    && !source.IsRvalue)
                    a = source.Storage;
                if (param->IsFunctionPointer && param->Pointer && !param->ElemPointer
                    && (param->IsAlias || param->IsRvalueRef || param->CxxConstRef()))
                {
                    // FNREFCTOR: reference values carry code addresses, not their alias slots.
                    const bool sourceFunctionReference = source.IsCxxFunctionReferenceValue
                        || IsCxxFunctionCallResultArgument(source)
                        || (source.TypeAndValue.IsAlias && source.TypeAndValue.IsFunctionPointer
                            && !source.TypeAndValue.IsCxxRefToPointer);
                    if (sourceFunctionReference)
                        a = source.Primary != nullptr ? source.Primary : LoadArgStorage(source);
                    else if (source.TypeAndValue.IsFunctionPointer && source.Storage != nullptr)
                        a = source.Storage;
                    // FNREFCTOR: a named function or a returned C++ function reference is its code address.
                    else if ((IsCxxFunctionDesignatorArgument(source) || IsCxxFunctionCallResultArgument(source)
                            || source.IsCxxFunctionReferenceValue)
                        && i + 1 < st.paramSpellings.size()
                        && CxxBraceFieldIsFunctionReference(st.paramSpellings[i + 1])) {}
                    else
                    {
                        llvm::Type* pointerValueType = BuildThinFnPtrType(*param);
                        auto* temp = AllocaAtEntry(pointerValueType, nullptr, "ctor.fnref");
                        builder->CreateStore(a, temp);
                        a = temp;
                    }
                }
                // A derived object at a trivially copyable by-value base parameter passes its base
                // subobject (non-zero offset under multiple inheritance), not the object start.
                if (!source.TypeAndValue.Pointer && !param->Pointer && !param->IsAlias
                    && !param->IsRvalueRef && !param->ElemPointer
                    && !IsForeignNontrivialCxxClass(param->TypeName)
                    && IsCxxDerivedToBaseValue(source.TypeAndValue, *param, nullptr))
                {
                    llvm::Value* address = source.Storage;
                    if (address == nullptr && a != nullptr && a->getType()->isStructTy()
                        && a->getType()->isSized())
                    {
                        address = AllocaAtEntry(a->getType(), nullptr, "ctor.slicearg", 0);
                        builder->CreateStore(a, address);
                    }
                    if (llvm::Type* baseType = GetType(*param);
                        address != nullptr && baseType != nullptr
                        && LowerCxxReferenceToBase(source.TypeAndValue.TypeName, param->TypeName,
                                                   source, address))
                        a = builder->CreateLoad(baseType, address, "ctor.slice");
                }
                uint64_t offset = 0;
                bool inaccessible = false;
                if (source.TypeAndValue.Pointer && param->Pointer && !source.TypeAndValue.ElemPointer
                    && (IsCxxDerivedToBasePointer(source.TypeAndValue, *param)
                        || IsCxxDerivedToClangBasePointer(source.TypeAndValue, *param)))
                {
                    a = LowerCxxPointerToBase(source.TypeAndValue.TypeName, param->TypeName, false,
                                              a, SpellType(*this, source.TypeAndValue),
                                              SpellType(*this, *param), "the argument");
                }
                else if (source.TypeAndValue.Pointer && param->Pointer
                    && IsCxxDerivedToBasePointer(source.TypeAndValue, *param)
                    && FindCxxBaseOffset(source.TypeAndValue.TypeName, param->TypeName,
                                         offset, inaccessible))
                {
                    a = EmitCxxBaseAdjust(a, offset);
                }
                // A class pointer parameter bound as `void*` still takes the base subobject.
                else if (std::string spelledBase; source.TypeAndValue.Pointer && param->Pointer
                         && param->TypeName == "void")
                {
                    bool bySpelling = false;
                    if (CxxSpelledClassPointerRelation(
                            CxxStructorReferentSpelling(typeName, st.linkageName, i + 1,
                                                        st.params.size()),
                            *param, source.TypeAndValue, spelledBase, bySpelling)
                        == CxxSpelledParamRelation::Base)
                    {
                        TypeAndValue spelledParam{ .TypeName = spelledBase };
                        spelledParam.Pointer = true;
                        a = LowerCxxPointerToBase(
                            source.TypeAndValue.TypeName, spelledBase, bySpelling, a,
                            SpellType(*this, source.TypeAndValue),
                            bySpelling ? spelledBase + "*" : SpellType(*this, spelledParam),
                            "the argument");
                    }
                }
                else if (!source.TypeAndValue.Pointer && param->IsAlias && !param->ElemPointer
                         && IsCxxDerivedToBaseValue(source.TypeAndValue, *param, nullptr))
                {
                    llvm::Value* address = source.Storage;
                    if (address == nullptr && a != nullptr && a->getType()->isStructTy()
                        && a->getType()->isSized())
                    {
                        address = AllocaAtEntry(a->getType(), nullptr, "ctor.refarg", 0);
                        builder->CreateStore(a, address);
                    }
                    if (address != nullptr
                        && LowerCxxReferenceToBase(source.TypeAndValue.TypeName, param->TypeName,
                                                   source, address))
                        a = address;
                }
                // An opaque `void&` whose harvested referent is a base of the argument class
                // binds the base subobject, not the object start.
                else if (!source.TypeAndValue.Pointer && param->Pointer && !param->ElemPointer
                         && (param->IsAlias || param->IsRvalueRef || param->CxxConstRef())
                         && param->TypeName == "void"
                         && IsForeignCxxClassWithConstructors(source.TypeAndValue.TypeName)
                         && (source.Storage != nullptr
                             || (a != nullptr && a->getType()->isStructTy())))
                {
                    const std::string referent = CxxStructorReferentSpelling(
                        typeName, st.linkageName, i + 1, st.params.size());
                    llvm::Value* address = source.Storage;
                    if (address == nullptr)
                    {
                        address = AllocaAtEntry(a->getType(), nullptr, "ctor.refarg", 0);
                        builder->CreateStore(a, address);
                    }
                    a = address;
                    cxxVirtualBaseRefusal_.clear();
                    const CxxBaseRoutes routes = referent.empty() ? CxxBaseRoutes{}
                        : CollectCxxBaseRoutes(source.TypeAndValue.TypeName,
                                               SqueezeCxxSpelling(referent), true);
                    // A virtual or ambiguous referent of a non-complete object: clang converts.
                    if (routes.NeedsClang()
                        && (routes.nonVirtual > 0 || !IsCxxCompleteObjectValue(source)))
                        a = LowerCxxPointerToBase(source.TypeAndValue.TypeName, referent, true,
                                                  address, SpellType(*this, source.TypeAndValue),
                                                  referent, "the reference");
                    else if (!referent.empty()
                        && FindCxxReferentSpellingOffset(source.TypeAndValue.TypeName, referent,
                                                         offset, &source))
                        a = EmitCxxBaseAdjust(address, offset);
                    else if (!cxxVirtualBaseRefusal_.empty())
                        LogError(cxxVirtualBaseRefusal_);
                    cxxVirtualBaseRefusal_.clear();
                }
                // A C++ reference parameter takes the ARGUMENT's address, the same binding the
                // free and member call paths use; a copy loses every write the callee makes.
                else if (!source.TypeAndValue.Pointer && param->Pointer && !param->ElemPointer
                         && (param->IsAlias || param->IsRvalueRef || param->CxxConstRef())
                         && source.Storage != nullptr
                         && !source.IsCxxFunctionReferenceValue
                         && !IsCxxFunctionCallResultArgument(source)
                         && (param->TypeName == source.TypeAndValue.TypeName
                             || (param->TypeName == "void"
                                 && IsForeignCxxClassWithConstructors(
                                     source.TypeAndValue.TypeName))))
                {
                    a = source.Storage;
                }
            }
            // `T&&` where T is itself a pointer receives the pointer VALUE through a temporary
            // slot; passing `&x` directly makes the callee read x's bytes as an address.
            if (param != nullptr && param->IsRvalueRef && param->ElemPointer
                && a != nullptr && a->getType()->isPointerTy())
            {
                TypeAndValue referent = *param;
                referent.ElemPointer = false;
                referent.Pointer = true;
                referent.PointerDepth = 1;
                referent.IsAlias = false;
                referent.IsRvalueRef = false;
                if (llvm::Type* refTy = GetType(referent); refTy != nullptr
                    && refTy->isPointerTy())
                {
                    auto* temp = AllocaAtEntry(refTy, nullptr, "ctor.rrefarg");
                    builder->CreateStore(a, temp);
                    a = temp;
                }
            }
            // A reference parameter with no addressable argument left keeps its materialized
            // temporary; passing the raw value would hand the callee an integer as an address.
            if (param != nullptr && param->Pointer && a != nullptr
                && !a->getType()->isPointerTy()
                && (a->getType()->isStructTy()
                    || ((param->IsAlias || param->IsRvalueRef || param->CxxConstRef())
                        && !param->ElemPointer
                        && llvm::FunctionType::isValidArgumentType(a->getType()))))
            {
                // The temporary holds the REFERENT, not the argument: a CFlat integer literal
                // arrives as i8, and a 1-byte buffer read back as `int` is garbage.
                llvm::Type* refTy = a->getType();
                if ((param->IsAlias || param->IsRvalueRef || param->CxxConstRef())
                    && !param->ElemPointer)
                {
                    TypeAndValue referent = *param;
                    referent.Pointer = false;
                    referent.IsAlias = false;
                    referent.IsRvalueRef = false;
                    llvm::Type* rt = GetType(referent);
                    if (rt != nullptr && rt != refTy
                        && (rt->isIntegerTy() || rt->isFloatingPointTy())
                        && (refTy->isIntegerTy() || refTy->isFloatingPointTy()))
                    {
                        a = CreateCast(a, rt, param->IsUnsignedInteger() == -1, referent.IsUnsignedInteger() != -1);
                        refTy = a->getType();
                    }
                }
                auto* temp = AllocaAtEntry(refTy, nullptr, "ctor.refarg");
                builder->CreateStore(a, temp);
                a = temp;
            }
            args.push_back(a);
        }
        // Omitted trailing parameters take their constant C++ defaults; class defaults are built
        // in their slots by the generated initializer, after the explicit arguments.
        const bool directDefaults = args.size() < st.params.size()
            && CxxCtorDefaultsDirect(typeName, st, args.size());
        // Built at their by-value lowering below, so explicit copies run first (as clang does).
        std::vector<llvm::AllocaInst*> directDefaultSlots;
        auto constructDirectDefault = [&](size_t i) {
            llvm::AllocaInst* defaultSlot = directDefaultSlots[i];
            directDefaultSlots[i] = nullptr;
            auto* initTy = llvm::FunctionType::get(builder->getVoidTy(),
                { builder->getInt32Ty(), builder->getPtrTy() }, false);
            CreateCallOrInvoke(initTy, module->getOrInsertFunction(
                    CxxDefaultInitHelperName(st.linkageName), initTy).getCallee(),
                { builder->getInt32(static_cast<int>(i)), defaultSlot }, /*mayUnwind*/ true);
            if (!IsCxxParamDestroyedInCallee(st.params[i].TypeName))
                RegisterOwnedCxxParamTempAt(defaultSlot, st.params[i].TypeName,
                                            pendingOwnedStructTemps.size());
            return defaultSlot;
        };
        for (size_t i = args.size(); i < st.params.size() && i < st.defaultArgs.size(); ++i)
        {
            if (directDefaults && st.defaultArgs[i].kind == "nonconst")
            {
                llvm::Type* classTy = GetType(TypeAndValue{ .TypeName = st.params[i].TypeName });
                if (classTy == nullptr) break;
                auto* defaultSlot = AllocaAtEntry(classTy, nullptr, "cxx.default.arg");
                directDefaultSlots.resize(st.params.size(), nullptr);
                directDefaultSlots[i] = defaultSlot;
                args.push_back(defaultSlot);
                continue;
            }
            llvm::Value* v = MaterializeCxxDefaultArgument(st.defaultArgs[i], st.params[i]);
            if (v == nullptr) break;
            args.push_back(v);
        }
        if (args.size() != st.params.size())
        {
            LogError(std::format("C++ special member of '{}' expects {} argument(s), got {}",
                                 DisplayCxxClassName(typeName),
                                 (uint64_t)st.params.size() - 1,
                                 (uint64_t)args.size() - 1));
            return false;
        }
        FunctionSymbol sym;
        sym.UniqueName = st.linkageName;
        sym.SourceName = st.linkageName;
        sym.Function = fn;
        sym.ReturnType = st.ret;
        sym.Parameters = st.params;
        sym.External = true;
        sym.IsCxx = true;
        sym.IsNoexcept = st.isNoexcept;
        cxxNoexceptByFunction_[fn] = sym.IsNoexcept;
        sym.Recipe = recipe;
        /*
         * Same rule the ordinary call path applies (M4b): a foreign NONTRIVIAL C++ class crossing
         * by value is arranged Indirect-without-byval, so the caller hands over a pointer to
         * storage it owns and the object must be copy- or move-CONSTRUCTED into it. The generic
         * ByVal lowering would alloca+store the loaded struct instead, which aliases the source's
         * heap buffer: `SGD(lin.parameters(), sopt)` then destroys the returned vector while the
         * optimizer holds the same buffer. Under Itanium the caller destroys the temp after the
         * call, so it joins the end-of-statement owned-temp list.
         */
        std::vector<llvm::Value*> indirectArgAddrs;
        size_t insertedCxxParamTemps = 0;
        if (recipe.hasLowering && callArgVars != nullptr)
            for (size_t i = 1; i < recipe.paramSlots.size() && i < st.params.size(); ++i)
            {
                const bool registerOwned = IsCxxRegisterCalleeOwnedSlot(sym, i);
                if (recipe.paramSlots[i].kind != AbiSlot::ByVal && !registerOwned) continue;
                const std::string& pn = st.params[i].TypeName;
                if (!IsForeignNontrivialCxxClass(pn)) continue;
                llvm::Type* objectTy = registerOwned ? GetType(TypeAndValue{ .TypeName = pn })
                                                     : recipe.paramSlots[i].structTy;
                if (i < directDefaultSlots.size() && directDefaultSlots[i] != nullptr)
                {
                    indirectArgAddrs.resize(recipe.paramSlots.size(), nullptr);
                    indirectArgAddrs[i] = constructDirectDefault(i);
                    continue;
                }
                const size_t argIndex = i - 1;
                if (argIndex >= callArgVars->size()
                    || (*callArgVars)[argIndex].Storage == nullptr)
                {
                    LogError(std::format(
                        "cannot pass C++ class '{}' by value to a constructor of '{}': the "
                        "argument must be a variable, a field or another addressable object so "
                        "its copy constructor can run", DisplayCxxClassName(pn),
                        DisplayCxxClassName(typeName)));
                    continue;
                }
                // A prvalue argument is the parameter object itself (C++17 elision), as for calls.
                if (IsOwnedCxxPrvalueArgument((*callArgVars)[argIndex], objectTy))
                {
                    if (IsCxxParamDestroyedInCallee(pn) && !registerOwned)
                        UnregisterOwnedStructTemp((*callArgVars)[argIndex].Storage);
                    indirectArgAddrs.resize(recipe.paramSlots.size(), nullptr);
                    indirectArgAddrs[i] = (*callArgVars)[argIndex].Storage;
                    continue;
                }
                auto* temp = AllocaAtEntry(objectTy, nullptr, "cxx.argtemp",
                                           recipe.paramSlots[i].align);
                const bool useMove = (*callArgVars)[argIndex].IsExplicitMove
                    || (*callArgVars)[argIndex].CxxParamLastUse;
                // A derived source copies its base subobject (non-zero offset under multiple inheritance).
                llvm::Value* copySource = (*callArgVars)[argIndex].Storage;
                if (!(*callArgVars)[argIndex].TypeAndValue.Pointer
                    && IsCxxDerivedToBaseValue((*callArgVars)[argIndex].TypeAndValue,
                                               TypeAndValue{ .TypeName = pn }, nullptr)
                    && !LowerCxxReferenceToBase((*callArgVars)[argIndex].TypeAndValue.TypeName, pn,
                                                (*callArgVars)[argIndex], copySource))
                    continue;
                if (!EmitCxxCopyOrMoveConstruct(pn, temp, copySource,
                                                useMove,
                                                "into a by-value constructor parameter", {},
                                                CxxConstReceiverKind((*callArgVars)[argIndex]) != 0))
                    continue;
                if (!IsCxxParamDestroyedInCallee(pn) || registerOwned)
                {
                    size_t index = pendingOwnedStructTemps.size();
                    if ((*callArgVars)[argIndex].HasOwnedStructTempRange)
                        index = (*callArgVars)[argIndex].OwnedStructTempEnd + insertedCxxParamTemps;
                    RegisterOwnedCxxParamTempAt(temp, pn, index);
                    ++insertedCxxParamTemps;
                }
                if (useMove && (*callArgVars)[argIndex].IsRvalue)
                    DestroyMovedCxxArgSourceTemp((*callArgVars)[argIndex].Storage, temp);
                if ((*callArgVars)[argIndex].CxxParamLastUse
                    && !(*callArgVars)[argIndex].IsElementAccess
                    && (*callArgVars)[argIndex].FieldName.empty())
                {
                    const std::string sourceName = (*callArgVars)[argIndex].CallerName.empty()
                        ? (*callArgVars)[argIndex].TypeAndValue.VariableName
            : (*callArgVars)[argIndex].CallerName.get();
                    MarkVariableMoved(sourceName);
                }
                indirectArgAddrs.resize(recipe.paramSlots.size(), nullptr);
                indirectArgAddrs[i] = temp;
            }
        for (size_t i = 0; i < directDefaultSlots.size(); ++i)
            if (directDefaultSlots[i] != nullptr)
            {
                auto* defaultValue = constructDirectDefault(i);
                if (recipe.hasLowering && i < recipe.paramSlots.size()
                    && (recipe.paramSlots[i].kind == AbiSlot::ByVal || IsCxxRegisterCalleeOwnedSlot(sym, i))
                    && IsForeignNontrivialCxxClass(st.params[i].TypeName))
                {
                    indirectArgAddrs.resize(recipe.paramSlots.size(), nullptr);
                    indirectArgAddrs[i] = defaultValue;
                }
            }
        // The argument values are loaded: a by-value `move f` nulls its source BEFORE the call, so
        // a write the constructor makes to the source survives (no after-call pass nulls it).
        // The before-call transfer pass, as a C++ method call runs it: a `move p` into a `T*`
        // parameter is consumed here, not only after the call.
        std::vector<NamedVariable> transferArgs;
        if (callArgVars != nullptr && !callArgVars->empty())
        {
            NamedVariable self;
            self.Primary = slot;
            self.Storage = slot;
            self.BaseType = slot->getType();
            if (!st.params.empty()) self.TypeAndValue = st.params.front();
            transferArgs.reserve(callArgVars->size() + 1);
            transferArgs.push_back(std::move(self));
            transferArgs.insert(transferArgs.end(), callArgVars->begin(), callArgVars->end());
            ApplyMoveParamTransfer(typeName, st.params, transferArgs,
                                   /*paramsCarryAllocAlign=*/false,
                                   /*calleeIsMethod=*/false,
                                   /*beforeCall=*/true,
                                   /*calleeIsCxx=*/true);
        }
        // A constructor or assignment without noexcept can throw into this frame's cleanup.
        const bool mayUnwind = CalleeMayUnwind(sym);
        HandOverCxxRegisterArguments(sym, indirectArgAddrs, args);
        if (extraArgVars == nullptr) RefuseUnplannedCallbackArguments(args);
        if (recipe.hasLowering)
            EmitAbiLoweredCall(sym, args, assignmentResultTemp,
                               indirectArgAddrs.empty() ? nullptr : &indirectArgAddrs,
                               nullptr, nullptr, mayUnwind);
        else
            CreateFunctionCall(fn, args, mayUnwind, sym.HasCFlatDefinition());
        if (assignmentResultTemp != nullptr)
        {
            if (assignmentResultLiveFlag != nullptr && currentFunction != nullptr)
                pendingOwnedStructTemps.push_back({ assignmentResultTemp, typeName,
                    &currentFunction->getEntryBlock(), assignmentResultLiveFlag });
            else
                RegisterOwnedStructTemp(assignmentResultTemp, typeName);
            if (assignmentResultLiveFlag != nullptr)
                builder->CreateStore(builder->getInt1(true), assignmentResultLiveFlag);
        }
        if (!transferArgs.empty())
            ApplyMoveParamTransfer(typeName, st.params, transferArgs,
                                   /*paramsCarryAllocAlign=*/false,
                                   /*calleeIsMethod=*/false,
                                   /*beforeCall=*/false,
                                   /*calleeIsCxx=*/true);
        return true;
    }

llvm::Function* LLVMBackend::GetOrCreateCxxClassDestructor(const std::string& typeName)
{
        const std::string stableTypeName = typeName;
        EnsureCxxRecordProjected(stableTypeName, false);
        auto dsIt = dataStructures.find(stableTypeName);
        if (dsIt == dataStructures.end()) return nullptr;
        if (dsIt->second.Destructor != nullptr) return dsIt->second.Destructor;
        const CxxClassInfo* info = GetCxxClassInfo(stableTypeName);
        if (info == nullptr || !info->hasDtor) return nullptr;
        const CxxClassInfo::Structor destructor = info->destructor;
        AbiRecipe recipe;
        llvm::Function* fn = GetOrCreateCxxStructor(stableTypeName, destructor, recipe);
        if (fn == nullptr) return nullptr;
        // The complete-object destructor takes exactly 'this' and (on Itanium) returns it. That
        // is call-compatible with the shape EmitFullDestructorOverStorage emits, so the C++
        // symbol IS the class's CFlat destructor - no wrapper, no second cleanup mechanism.
        if (fn->arg_size() != 1) return nullptr;
        RegisterDestructor(stableTypeName, fn);
        return fn;
    }

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::FindCxxDefaultCtor(const std::string& typeName) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return nullptr;
        std::string ambiguityError;
        if (const_cast<LLVMBackend*>(this)->CxxDefaultCtorAmbiguityError(
                typeName, ambiguityError))
            return nullptr;
        for (const auto& c : info->constructors)
            if (c.access == cflat_cinterop::AccessPublic && c.isDefaultCtor
                && (c.params.size() == 1 || CxxConstantDefaultsFrom(c, 1)))
                return &c;
        return nullptr;
}

bool LLVMBackend::HasNonPublicCxxDefaultCtor(const std::string& typeName) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end())
        {
            const size_t specialization = typeName.find('$');
            if (specialization != std::string::npos)
                record = cxxRecordEntries_.find(typeName.substr(0, specialization));
        }
        if (record == cxxRecordEntries_.end()) return false;
        return std::any_of(record->second.members.begin(), record->second.members.end(),
            [](const auto& member) {
                return member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && member.isDefaultCtor && member.access != cflat_cinterop::AccessPublic;
            });
}

bool LLVMBackend::CxxDefaultCtorAmbiguous(const std::string& typeName) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return false;
        size_t callable = 0;
        for (const auto& c : info->constructors)
            if (c.isDefaultCtor && (c.params.size() == 1 || CxxConstantDefaultsFrom(c, 1)))
                ++callable;
        // T88: a private or protected default constructor is still a candidate for clang's
        // overload resolution, so it competes with a public one that takes defaulted arguments.
        if (HasNonPublicCxxDefaultCtor(typeName)) ++callable;
        return callable > 1;
}

bool LLVMBackend::CxxDefaultCtorAmbiguityError(const std::string& typeName,
                                               std::string& error)
{
        error.clear();
        if (!CxxDefaultCtorAmbiguous(typeName)) return false;
        std::string wrapperName;
        std::string clangError;
        RequestCxxVariadicConstructor(typeName, {}, wrapperName, clangError);
        if (clangError.find("ambiguous") == std::string::npos) return false;
        const std::string detail = CxxFirstDiagnosticLine(clangError);
        error = std::format("C++ class '{}' has ambiguous default construction{}",
                            DisplayCxxClassName(typeName),
                            detail.empty() ? "" : std::format(": {}", detail));
        return true;
}

bool LLVMBackend::CxxEmptyBraceUsesListCtor(const std::string& typeName)
{
        std::string ambiguity;
        std::string bindError;
        TryBindCxxImplicitDefaultCtor(typeName, bindError);
        if (FindCxxDefaultCtor(typeName) != nullptr) return false;
        if (CxxDefaultCtorAmbiguityError(typeName, ambiguity)) return false;
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        for (const auto& member : Pin(record->second.members))
            if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                && member.paramTypes.size() >= 2
                && CxxBraceContainerKindOf(member.paramTypes[1]) == CxxBraceContainerKind::InitializerList)
                return true;
        return false;
}

/*
 * Default-CONSTRUCT every element of a C++-class array (`T[N] a = default;`, `new T[n]`).
 * The whole-array zeroinitializer these paths used to store skipped the constructor entirely
 * while the scope-exit / delete path already destroyed each element, so a class whose default
 * constructor establishes an invariant was destroyed having never been constructed, and a
 * polymorphic element was left with a null vptr. `count` may be a runtime value.
 * Returns false with `error` set when the class has no default constructor cflat can call.
 */
bool LLVMBackend::EmitCxxArrayDefaultConstruction(const std::string& typeName, llvm::Value* base,
                                                  llvm::Type* elemTy, llvm::Value* count,
                                                  std::string& error)
{
        if (base == nullptr || elemTy == nullptr || count == nullptr) return true;
        std::string bindError;
        TryBindCxxImplicitDefaultCtor(typeName, bindError);
        const CxxClassInfo::Structor* ctor = FindCxxDefaultCtor(typeName);
        if (ctor == nullptr)
        {
            if (CxxDefaultCtorAmbiguityError(typeName, error)) return false;
            const CxxClassInfo* info = GetCxxClassInfo(typeName);
            error = std::format(
                "C++ class '{}' has no default constructor cflat can call{}, so an array of it "
                "cannot be default-initialized - declare the array as '{}*[N]' and allocate each "
                "element with 'new {}(args)'", DisplayCxxClassName(typeName),
                info != nullptr && info->hasDeletedDefaultCtor ? " (it is deleted)" : "",
                DisplayCxxClassName(typeName), DisplayCxxClassName(typeName));
            return false;
        }
        auto callCtor = [&](llvm::Value* elemPtr) {
            EmitCxxStructorCall(typeName, *ctor, elemPtr, {});
        };

        // A constant extent reuses the walk the per-element DESTRUCTOR uses, so the two
        // traversals cannot drift; a runtime `new T[n]` needs its own counted loop. Either way a
        // throwing constructor destroys only the elements before it.
        if (auto* constCount = llvm::dyn_cast<llvm::ConstantInt>(count))
        {
            EmitArrayConstructionWalk(base, elemTy, constCount->getZExtValue(), typeName, callCtor);
            return true;
        }

        auto* i64Ty = builder->getInt64Ty();
        llvm::Value* total = builder->CreateZExtOrTrunc(count, i64Ty, "cxxarr.n");
        auto* fn = builder->GetInsertBlock()->getParent();
        auto* preBB = builder->GetInsertBlock();
        auto* loopBB = llvm::BasicBlock::Create(*context, "cxxarrctor.loop", fn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "cxxarrctor.done", fn);
        builder->CreateCondBr(builder->CreateICmpUGT(total, builder->getInt64(0)), loopBB, doneBB);

        builder->SetInsertPoint(loopBB);
        auto* idx = builder->CreatePHI(i64Ty, 2, "cxxarrctor.i");
        idx->addIncoming(builder->getInt64(0), preBB);
        {
            UnwindPartialScope builtElements(*this);
            NoteUnwindArrayPrefix(base, elemTy, idx, typeName);
            callCtor(builder->CreateInBoundsGEP(elemTy, base, { idx }, "cxxarrelem"));
        }
        auto* next = builder->CreateAdd(idx, builder->getInt64(1), "cxxarrctor.next");
        idx->addIncoming(next, builder->GetInsertBlock());
        builder->CreateCondBr(builder->CreateICmpULT(next, total), loopBB, doneBB);
        builder->SetInsertPoint(doneBB);
        return true;
    }

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::FindCxxCopyCtor(
        const std::string& typeName, bool constSource, bool allowExplicit) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return nullptr;
        const CxxClassInfo::Structor* mutableCopy = nullptr;
        const CxxClassInfo::Structor* constCopy = nullptr;
        for (const auto& c : info->constructors)
            if (c.isCopyCtor)
            {
                if (c.isExplicit && !allowExplicit) continue;
                const bool takesConst = c.params.size() > 1 && c.params[1].CxxConstRef();
                if (takesConst && constCopy == nullptr) constCopy = &c;
                else if (!takesConst && mutableCopy == nullptr) mutableCopy = &c;
            }
        return constSource ? constCopy : mutableCopy != nullptr ? mutableCopy : constCopy;
    }

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::FindCxxMoveCtor(const std::string& typeName) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return nullptr;
        for (const auto& c : info->constructors)
            if (c.isMoveCtor) return &c;
        return nullptr;
    }

bool LLVMBackend::TryGetCxxNamedReturnCtorReachability(const std::string& typeName,
                                                        bool& reachable) const
{
        const auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end() || !record->second.isCxx) return false;

        bool hasMoveCtor = false;
        bool hasCopyCtor = false;
        bool moveReachable = false;
        bool copyReachable = false;
        bool uncertain = false;
        unsigned moveCount = 0;
        unsigned copyCount = 0;
        for (const auto& member : Pin(record->second.members))
        {
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor) continue;
            if (!member.isMoveCtor && !member.isCopyCtor) continue;
            if (member.isMoveCtor) { hasMoveCtor = true; ++moveCount; }
            if (member.isCopyCtor) { hasCopyCtor = true; ++copyCount; }
            if (member.requiresConstructorWrapper || member.needsLocalDefinition
                || !member.bindRefusal.empty())
            {
                uncertain = true;
                continue;
            }
            if (member.isDeleted || member.access != cflat_cinterop::AccessPublic) continue;
            if (member.isMoveCtor) moveReachable = true;
            if (member.isCopyCtor) copyReachable = true;
        }
        if (moveCount > 1 || copyCount > 1) uncertain = true;

        // A declared move constructor wins for an xvalue, including when it is private or deleted.
        if (hasMoveCtor && !uncertain)
        {
            reachable = moveReachable;
            return true;
        }
        if (hasMoveCtor || uncertain) return false;

        // With no declared move constructor, a public copy constructor accepts the named local.
        if (hasCopyCtor)
        {
            if (!uncertain)
            {
                reachable = copyReachable;
                return true;
            }
            return false;
        }
        if (record->second.hasCopyCtor && !record->second.hasDeletedCopyCtor)
        {
            reachable = true;
            return true;
        }
        return false;
}

/*
 * Constructor overload selection for `T(args)`. Arity first, then a per-argument compatibility
 * test that is deliberately narrow: a scalar matches a scalar of the same CFlat family, a
 * pointer matches a pointer, and a T-shaped argument matches the copy/move leg. Anything
 * outside that is refused rather than silently coerced - a wrong overload on a nontrivial type
 * corrupts an object, and clang's own ranking is not available at this point.
 */
/*
 * The listed pick, with every pick whose body fails to instantiate refused and the selection
 * re-run without it, as a request-time refusal did before bodies moved to demand.
 */
std::string LLVMBackend::CxxCtorNoMatchReason(const std::vector<TypeAndValue>& argTypes) const
{
        // Name the argument types: with several same-arity overloads, "no match" alone does not say
        // which argument is the problem.
        std::string args;
        for (const auto& a : argTypes)
        {
            if (!args.empty()) args += ", ";
            // VOLREF: a volatile pointee or pointer object keeps its qualifier in the spelling.
            TypeAndValue named = a;
            if (named.TypeName.empty()) named.TypeName = a.Rare.get().CxxSpellingHint;
            std::string spelled;
            const bool volatilePointee = named.Pointer && (named.IsCxxPointeeVolatile || named.CxxVolatileMask != 0);
            if (!volatilePointee || !CxxPointerTypeSpelling(named, spelled)) spelled = SpellType(*this, named);
            if (named.Pointer && named.CxxTopLevelVolatile && !spelled.empty()) spelled += " volatile";
            args += "'" + spelled + "'";
        }
        return std::format("has no constructor whose parameter types match these arguments ({})", args);
}

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::SelectCxxConstructor(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes,
        std::string& why, bool allowNumericConversions,
        const std::vector<NamedVariable>* argVars, bool allowExplicit,
        bool allowScalarNarrowing) const
{
        auto* self = const_cast<LLVMBackend*>(this);
        bool checkedDefaultedSinks = false;
        for (int attempt = 0;; ++attempt)
        {
            const CxxClassInfo::Structor* found = SelectCxxConstructorListed(
                typeName, argTypes, why, allowNumericConversions, argVars, allowExplicit,
                allowScalarNarrowing);
            if (found == nullptr && !checkedDefaultedSinks && argVars != nullptr)
            {
                // A const T& constructor needing a non-constant default (MSVC's allocator) is never
                // picked, so its body is never demanded: check it so the copy-sink refusal can name it.
                checkedDefaultedSinks = true;
                bool refused = false;
                if (auto record = cxxRecordEntries_.find(typeName); record != cxxRecordEntries_.end())
                    for (const auto& member : Pin(record->second.members))
                    {
                        if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                            || member.name != "__ctor" || member.linkageName.empty()
                            || !member.bindRefusal.empty()
                            || member.paramTypes.size() <= argVars->size() + 1)
                            continue;
                        bool sink = false;
                        for (size_t i = 0; !sink && i < argVars->size(); ++i)
                        {
                            std::string argSpelling;
                            sink = IsCopyDeletedCxxLvalue((*argVars)[i])
                                && CxxSpellingForCflatType((*argVars)[i].TypeAndValue.TypeName, argSpelling)
                                && member.paramTypes[i + 1] == "const " + argSpelling + " &";
                        }
                        if (!sink) continue;
                        const std::string symbol = member.linkageName;
                        if (std::string error = self->CheckCxxDemand(symbol); !error.empty())
                        {
                            self->RefuseCxxDemandMember(symbol, error);
                            refused = true;
                            break;
                        }
                    }
                if (refused) continue;
            }
            if (found == nullptr || found->isDeleted || found->linkageName.empty() || attempt >= 8)
                return found;
            const std::string symbol = found->linkageName;
            const std::string error = self->CheckCxxDemand(symbol);
            if (error.empty()) return found;
            self->RefuseCxxDemandMember(symbol, error);
            return found;
        }
}

bool LLVMBackend::CxxConstructorThunkParameterIsReference(
        const std::string& typeName, const std::vector<NamedVariable>& arguments,
        size_t index, bool rvalueReference, bool& isReference, bool forceClangPick)
{
        isReference = false;
        const CxxClassInfo* classInfo = GetCxxClassInfoWithConstructors(typeName);
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end())
        {
            const size_t specialization = typeName.find('$');
            if (specialization != std::string::npos)
                record = cxxRecordEntries_.find(typeName.substr(0, specialization));
        }
        // A listed overload set that cannot pick (a user-defined conversion on another argument)
        // is resolved by clang through the thunk's mirror.
        bool needsClangPick = forceClangPick || (classInfo != nullptr && classInfo->hasCtorTemplate);
        if (record != cxxRecordEntries_.end())
        {
            needsClangPick = needsClangPick || !record->second.ctorTemplates.empty();
            for (const auto& member : Pin(record->second.members))
                if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && (member.variadic || member.requiresConstructorWrapper))
                    needsClangPick = true;
        }
        if (!needsClangPick) return false;

        // The generated thunk is lazy and cached; its extracted parameter spelling includes clang's pick.
        std::string wrapperName;
        std::string error;
        if (!RequestCxxVariadicConstructor(typeName, arguments, wrapperName, error))
            return false;
        auto signatures = cxxFunctionSignatures_.find(wrapperName);
        if (signatures == cxxFunctionSignatures_.end()) return false;
        for (auto signature = signatures->second.rbegin();
             signature != signatures->second.rend(); ++signature)
        {
            if (index + 1 >= signature->paramSpellings.size()) continue;
            const std::string& parameter = signature->paramSpellings[index + 1];
            isReference = rvalueReference ? parameter.ends_with("&&")
                                          : parameter.find('&') != std::string::npos;
            return true;
        }
        return false;
}

// [over.ics.rank] 3.2.1 integral / floating promotion of a scalar: bool and every integer narrower
// than int, to int; float to double. Other scalar conversions are plain conversions (rank 2).
static bool IsCxxPromotionTo(const std::string& from, const std::string& to)
{
        if (from == "float" && to == "double") return true;
        if (to != "int") return false;
        if (from == "bool") return true;
        LLVMBackend::TypeAndValue probe;
        probe.TypeName = from;
        return probe.IsInteger() > 0 && probe.IsInteger() < 32;
}

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::CxxClassPointerBoolCtor(
        const std::string& typeName, const std::string& pointerWhy) const
{
        if (pointerWhy.starts_with("matches more than one constructor overload")) return nullptr;
        std::string why;
        const TypeAndValue boolType{ .TypeName = "bool" };
        const auto* ctor = SelectCxxConstructor(typeName, { boolType }, why,
                                                /*allowNumericConversions*/ true, nullptr,
                                                /*allowExplicit*/ false);
        if (ctor == nullptr || ctor->params.size() < 2) return nullptr;
        // Only a bool parameter: a pointer has no standard conversion to any other arithmetic type.
        const TypeAndValue& p = ctor->params[1];
        if (p.Pointer || p.ElemPointer || ResolveTypeAlias(p.TypeName) != "bool"
            || (p.IsAlias && !p.IsRvalueRef && !p.CxxConstRef()))
            return nullptr;
        return ctor;
}

const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::SelectCxxConstructorListed(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes,
        std::string& why, bool allowNumericConversions,
        const std::vector<NamedVariable>* argVars, bool allowExplicit,
        bool allowScalarNarrowing) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) { why = "has no imported constructors"; return nullptr; }
        if (!info->layoutRefusal.empty()) { why = info->layoutRefusal; return nullptr; }
        auto scalarFamily = [](const TypeAndValue& tv) -> int {
            if (tv.Pointer) return 3;
            if (tv.TypeName == "float" || tv.TypeName == "double"
                || tv.TypeName == "longdouble") return 2;
            if (tv.TypeName == "bool") return 1;
            return 1;   // every remaining primitive is integral for selection purposes
        };
        auto scalarEquivalent = [](const TypeAndValue& a, const TypeAndValue& b) {
            if (a.TypeName == b.TypeName) return true;
            const int aBits = a.IsInteger();
            if (aBits != -1 && aBits == b.IsInteger())
                return a.IsUnsignedInteger() == b.IsUnsignedInteger();
            const int aFloat = a.IsFloatingPoint();
            return aFloat != -1 && aFloat == b.IsFloatingPoint();
        };
        auto argumentIsRvalue = [&](size_t index) {
            // Rvalue-ness must be PROVEN. Without argument provenance nothing is proven, and an
            // argument that has addressable storage or came back as a reference is an lvalue.
            if (argVars == nullptr || index >= argVars->size())
                return false;
            const NamedVariable& arg = (*argVars)[index];
            // The shared C++ predicate proves rvalue-ness the same way for every callee kind.
            return IsCxxRvalueReferenceArgument(arg);
        };
        auto isForeignClass = [&](const std::string& name) {
            return IsCxxRecord(name) || IsCxxLazyAliasSpecialization(name);
        };
        auto sameForeignClass = [&](const std::string& a, const std::string& b) {
            return isForeignClass(a) && isForeignClass(b)
                && ResolveTypeAlias(a) == ResolveTypeAlias(b);
        };
        auto scalarRvalueReference = [&](const TypeAndValue& want,
                                         const TypeAndValue& got, bool rvalue) {
            TypeAndValue referent = want;
            referent.Pointer = false;
            referent.ElemPointer = false;
            return want.Pointer && want.IsRvalueRef && !want.ElemPointer && !got.Pointer
                && rvalue && want.TypeName != "void" && !isForeignClass(want.TypeName)
                && scalarFamily(referent) == scalarFamily(got);
        };
        // The argument behind `got` when the caller has it (virtual-base conversions need it).
        auto compatible = [&](const TypeAndValue& want, const TypeAndValue& got) {
            // Opaque LLVM pointers compare equal regardless of indirection. Apply the same
            // proven depth rule used by call overload scoring before any pointer fast path.
            if (got.PointerDepthRefuses(want)) return false;
            // A function pointer converts to bool, but never to an integer constructor parameter.
            if ((got.IsFunctionPointer || got.TypeName == "__c_fn_ptr"
                    || !got.Rare.get().FuncPtrReturnTypeName.empty())
                && !want.Pointer && want.TypeName != "bool" && want.IsInteger() != -1)
                return false;
            if (got.IsScopedEnum)
                return IsScopedEnumMatch(got, want);
            // C++ function-pointer references use an indirect parameter slot, while a CFlat
            // function name supplies the pointer value itself. Bind the pointee's exact signature.
            if ((want.IsFunctionPointer || want.TypeName == "__c_fn_ptr")
                && (want.IsAlias || want.IsRvalueRef) && !want.ElemPointer && !got.Pointer)
            {
                std::vector<FuncPtrComponent> wantSignature, gotSignature;
                if (FuncPtrSignatureOf(want, wantSignature)
                    && FuncPtrSignatureOf(got, gotSignature))
                    return !FuncPtrSignaturesProvablyDiffer(want, got);
            }
            if (want.TypeName == got.TypeName && want.Pointer == got.Pointer)
            {
                if (!want.Pointer) return true;
                const uint32_t sourceMask = got.PointeeConstMask();
                const uint32_t targetMask = want.PointeeConstMask();
                if ((sourceMask & ~targetMask) != 0) return false;
                const uint32_t addedMask = targetMask & ~sourceMask;
                const int depth = std::max(got.ValuePointerDepth(), want.ValuePointerDepth());
                for (int level = 0; level < depth; ++level)
                {
                    if ((addedMask & TypeAndValue::ConstBitAt(level)) == 0) continue;
                    const uint32_t higherLevels = TypeAndValue::ConstBitsBelow(depth)
                        & ~TypeAndValue::ConstBitsThrough(level);
                    if ((targetMask & higherLevels) != higherLevels) return false;
                }
                return true;
            }
            if (want.Pointer && got.Pointer && (IsCxxDerivedToBasePointer(got, want)
                                                || IsCxxDerivedToClangBasePointer(got, want)))
                return true;                 // a public derived pointer converts to Base*
            if (want.Pointer && got.Pointer && want.IsRvalueRef && want.ElemPointer
                && !got.ElemPointer && dataStructures.count(want.TypeName) == 0
                && dataStructures.count(got.TypeName) == 0 && scalarEquivalent(want, got))
                return true;                 // a pointer rvalue-reference binds a pointer value
            if (want.Pointer && got.Pointer == false && want.IsAlias && !want.ElemPointer
                && IsCxxDerivedToBaseValue(got, want, nullptr))
                return true;                 // a public derived value binds to Base&
            // A public derived VALUE slices to a by-value base parameter: viable, then ranked. One
            // public non-virtual path only (a diamond is ambiguous), and a base copy ctor not deleted.
            if (!want.Pointer && !got.Pointer && IsCxxRecord(want.TypeName)
                && IsCxxDerivedToBaseValue(got, want, nullptr))
            {
                const auto routes = CollectCxxBaseRoutes(got.TypeName, want.TypeName, false);
                if (!routes.unknown && !routes.viaVirtual && routes.nonVirtual == 1
                    && routes.offsetPublic)
                    return true;
            }
            if (want.Pointer && !got.Pointer && (want.IsAlias || want.IsRvalueRef)
                && !want.ElemPointer && want.TypeName == "void"
                && IsForeignCxxClassWithConstructors(got.TypeName))
                return true;                 // a late-requested C++ class reference was opaque
            if (want.Pointer && !got.Pointer && (want.IsAlias || want.IsRvalueRef)
                && !want.ElemPointer && isForeignClass(want.TypeName)
                && isForeignClass(got.TypeName))
            {
                if (sameForeignClass(want.TypeName, got.TypeName))
                    return true;             // typedef and canonical identities share a referent
                std::string wantSpelling;
                std::string gotSpelling;
                if (CxxSpellingForCflatType(want.TypeName, wantSpelling)
                    && CxxSpellingForCflatType(got.TypeName, gotSpelling)
                    && SqueezeCxxSpelling(wantSpelling) == SqueezeCxxSpelling(gotSpelling))
                    return true;             // a typedef alias and its canonical class spelling
            }
            if (want.Pointer && !got.Pointer && (want.IsAlias || want.IsRvalueRef)
                && !want.ElemPointer && want.TypeName == got.TypeName
                && isForeignClass(want.TypeName))
                return true;                  // a class reference accepts a value of its referent
            // A reference to a PRIMITIVE is an indirect pointer at this stage; an lvalue of
            // exactly that type binds it (`HasRef(int&)` called with an `int` variable). An
            // rvalue reference is excluded: `optional<int>(in_place_t, int&&)` must not take it.
            if (want.Pointer && !got.Pointer && want.IsAlias && !want.IsRvalueRef
                && !want.ElemPointer && !got.ElemPointer && want.TypeName == got.TypeName
                && !isForeignClass(want.TypeName))
                return true;
            // A scalar C++ reference is represented as an indirect pointer at this stage, but
            // an ordinary pointer parameter is not a numeric conversion target. Without the
            // reference check, an integer index could select std::string(const char*) over size_t.
            if (allowNumericConversions && (want.CxxConstRef() || want.IsRvalueRef)
                && want.Pointer != got.Pointer
                && !want.ElemPointer && !got.ElemPointer
                && ((want.IsFloatingPoint() != -1 || want.IsInteger() != -1)
                    && (got.IsFloatingPoint() != -1 || got.IsInteger() != -1)))
                return true;                  // scalar references use an indirect pointer shape
            // A CFlat function value is a non-null pointer: a bool target (by value, or `const bool&`
            // binding a converted temporary) takes its truth, as clang's boolean conversion does.
            if (want.TypeName == "bool" && !want.ElemPointer
                && (!want.IsAlias || want.CxxConstRef()) && !want.IsRvalueRef
                && (got.IsFunctionPointer || got.TypeName == "__c_fn_ptr") && !got.ElemPointer)
                return true;
            if (want.Pointer != got.Pointer) return false;
            if (want.Pointer)
            {
                // C++ permits an object pointer to convert to void*. The reverse conversion
                // still needs an explicit cast, and function pointers are not object pointers.
                if (want.TypeName == "void" && !want.ElemPointer && !got.IsFunctionPointer
                    && (!got.PointeeConstBit() || want.PointeeConstBit()))
                    return true;
                // A pointer to a PRIMITIVE may be spelled with a CFlat synonym (`long`) while the
                // C++ declaration uses another name for the same width (`long long`, i.e. int64_t
                // in c10::IntArrayRef). Same width and signedness means the same pointer ABI.
                // Record pointers stay exact-only so unrelated classes cannot bind.
                if (want.ElemPointer != got.ElemPointer || want.TypeName == "void"
                    || got.TypeName == "void" || dataStructures.count(want.TypeName) != 0
                    || dataStructures.count(got.TypeName) != 0)
                    return false;
                return scalarEquivalent(want, got);
            }
            if (dataStructures.count(want.TypeName) != 0 || dataStructures.count(got.TypeName) != 0)
                return false;                 // record types must match exactly
            // Ordinary C++ scalar conversions are allowed when selecting a converting
            // constructor. Exact same-family matches still win through the exact counter.
            const bool boolTarget = !want.Pointer && want.TypeName == "bool";
            if (allowNumericConversions
                && ((want.IsFloatingPoint() != -1 && got.IsInteger() != -1)
                || (want.IsInteger() != -1 && got.IsFloatingPoint() != -1)
                || (boolTarget && (got.IsInteger() != -1 || got.IsFloatingPoint() != -1))))
                return true;
            // Scalar table (ruling 2026-10-09): a narrowing or other-enum argument is not a
            // match; clang would otherwise take it silently.
            if (!want.Pointer && !got.Pointer && !want.IsAlias && !got.IsAlias)
            {
                NamedVariable probe;
                probe.TypeAndValue = got;
                const ScalarArgConversion conv = ClassifyScalarArgConversion(probe, want);
                // Copy-initialization is not a call argument: clang takes a narrowing standard
                // conversion there (`E e = int` picks E(signed char)), so the caller may lift it.
                if (conv == ScalarArgConversion::EnumMismatch
                    || (conv == ScalarArgConversion::Narrow && !allowScalarNarrowing))
                    return false;
            }
            return scalarFamily(want) == scalarFamily(got);
        };

        auto fixedArrayPointerCompatible = [&](const CxxClassInfo::Structor& ctor,
                                               size_t parameterIndex,
                                               const TypeAndValue& want,
                                               const NamedVariable& argument) {
            auto* self = const_cast<LLVMBackend*>(this);
            if (!want.Pointer || want.IsCxxRefToPointer || want.IsFunctionPointer)
                return false;
            FunctionSymbol spelledCtor;
            spelledCtor.IsCxx = true;
            spelledCtor.UniqueName = ctor.linkageName;
            const std::string spelling = CxxReferenceParameterSpelling(spelledCtor, parameterIndex);
            if (spelling.empty() || CxxArrayReferenceSpelling(spelledCtor, parameterIndex))
                return false;

            std::vector<uint64_t> sourceDimensions;
            if (argument.TypeAndValue.ConstArraySize != 0)
            {
                sourceDimensions.push_back(argument.TypeAndValue.ConstArraySize);
                sourceDimensions.insert(sourceDimensions.end(),
                    argument.TypeAndValue.Rare.get().ConstInnerDimensions.begin(),
                    argument.TypeAndValue.Rare.get().ConstInnerDimensions.end());
            }
            else
                for (llvm::Type* arrayType = argument.BaseType;
                     llvm::isa_and_nonnull<llvm::ArrayType>(arrayType); )
                {
                    auto* fixedArray = llvm::cast<llvm::ArrayType>(arrayType);
                    sourceDimensions.push_back(fixedArray->getNumElements());
                    arrayType = fixedArray->getElementType();
                }
            if (sourceDimensions.empty()) return false;

            const std::string compact = SqueezeCxxSpelling(spelling);
            const size_t compactPointerArray = compact.find("(*)[");
            const size_t rawPointerArray = spelling.find("(*)");
            std::string elementSpelling;
            if (compactPointerArray != std::string::npos)
            {
                if (rawPointerArray == std::string::npos || sourceDimensions.size() < 2)
                    return false;
                elementSpelling = spelling.substr(0, rawPointerArray);
                std::string expectedDimensions;
                for (size_t dimension = 1; dimension < sourceDimensions.size(); ++dimension)
                    expectedDimensions += std::format("[{}]", sourceDimensions[dimension]);
                if (compact.substr(compactPointerArray + 3) != expectedDimensions)
                    return false;
            }
            else
            {
                if (sourceDimensions.size() != 1) return false;
                TypeAndValue target;
                if (!self->MapCTypeToTypeAndValue(spelling, target, true)
                    || !target.Pointer || target.ValuePointerDepth() != 1
                    || target.ElemPointer || target.IsFunctionPointer)
                    return false;
                if (target.TypeName == "void")
                {
                    const bool sourceConst = argument.TypeAndValue.PointeeConst()
                        || CxxArgumentPointeeConst(argument);
                    return !sourceConst || target.PointeeConstBit();
                }
                const size_t pointer = spelling.find('*');
                if (pointer == std::string::npos) return false;
                elementSpelling = spelling.substr(0, pointer);
            }

            TypeAndValue targetElement;
            if (!self->MapCTypeToTypeAndValue(elementSpelling, targetElement, true)
                || targetElement.Pointer || targetElement.ElemPointer
                || targetElement.IsFunctionPointer)
                return false;
            std::string sourceName = argument.InferSourceTypeName;
            if (sourceName.empty()) sourceName = argument.TypeAndValue.TypeName;
            const std::string sourceEnum = ResolveEnumTypeName(sourceName);
            const std::string targetEnum = ResolveEnumTypeName(targetElement.TypeName);
            bool sameElement = false;
            if (!sourceEnum.empty() || !targetEnum.empty())
                sameElement = !sourceEnum.empty() && !targetEnum.empty()
                    && ResolveTypeAlias(sourceEnum) == ResolveTypeAlias(targetEnum);
            else if (IsCxxRecord(sourceName) || IsCxxRecord(targetElement.TypeName))
                sameElement = IsCxxRecord(sourceName) && IsCxxRecord(targetElement.TypeName)
                    && ResolveTypeAlias(sourceName) == ResolveTypeAlias(targetElement.TypeName);
            else
                sameElement = !CanonicalPrimitiveTypeName(sourceName).empty()
                    && CanonicalPrimitiveTypeName(sourceName)
                        == CanonicalPrimitiveTypeName(targetElement.TypeName);
            if (!sameElement) return false;

            const bool sourceConst = argument.TypeAndValue.PointeeConst()
                || CxxArgumentPointeeConst(argument);
            const bool targetConst = compactPointerArray != std::string::npos
                ? CxxSpellingHasTopLevelConst(elementSpelling)
                : (CxxSpellingPointeeConstMask(spelling, 1) & 1u) != 0;
            return !sourceConst || targetConst;
        };

        bool rejectedIntegerFunctionPointer = false;
        bool rejectedFunctionPointerToInteger = false;
        size_t rejectedFunctionPointerIntegerParameter = 0;
        std::string rejectedFunctionPointerIntegerType;

        /*
         * An opaque `void&` parameter (its class was not requested when the constructor was
         * harvested) accepts any C++ class value. When the harvested C++ spelling names a
         * DIFFERENT class that is not a base of the argument, the binding is proven wrong:
         * `vector<T>(n, const allocator_type&)` must not take a T.
         */
        auto opaqueReferentMismatch = [&](const CxxClassInfo::Structor& c, size_t paramIndex,
                                          const TypeAndValue& want, const TypeAndValue& got,
                                          bool& sameReferent) {
            sameReferent = false;
            if (want.TypeName != "void" || !want.Pointer || got.Pointer
                || !(want.IsAlias || want.IsRvalueRef))
                return false;
            auto record = cxxRecordEntries_.find(typeName);
            if (record == cxxRecordEntries_.end()) return false;
            std::string referent;
            for (const auto& member : Pin(record->second.members))
                if (member.linkageName == c.linkageName && paramIndex < member.paramTypes.size()
                    && member.paramTypes.size() == c.params.size())
                {
                    referent = member.paramTypes[paramIndex];
                    break;
                }
            if (referent.starts_with("const ")) referent.erase(0, 6);
            while (!referent.empty() && (referent.back() == '&' || referent.back() == ' '))
                referent.pop_back();
            std::string argSpelling;
            if (referent.empty() || !CxxSpellingForCflatType(got.TypeName, argSpelling))
                return false;
            auto canonicalForeignIdentity = [&](const std::string& spelling) {
                TypeAndValue mapped;
                bool mappedForeign = false;
                if (!TryMapCxxForeignSpelling(spelling, mapped, mappedForeign)
                    || !mappedForeign)
                    return std::string();
                return ResolveTypeAlias(mapped.TypeName);
            };
            const std::string referentIdentity = canonicalForeignIdentity(referent);
            if (!referentIdentity.empty()
                && referentIdentity == canonicalForeignIdentity(argSpelling))
            {
                sameReferent = true;
                return false;
            }
            std::vector<std::string> pending{ got.TypeName };
            std::set<std::string> seen;
            while (!pending.empty())
            {
                const std::string name = pending.back();
                pending.pop_back();
                if (!seen.insert(name).second) continue;
                std::string spelling;
                if (CxxSpellingForCflatType(name, spelling) && spelling == referent)
                {
                    sameReferent = true;
                    return false;
                }
                if (std::string cppBase; IsCppStructName(name) && GetCppStructBase(name, cppBase))
                    pending.push_back(cppBase);
                const CxxClassInfo* classInfo = GetCxxClassInfo(name);
                if (classInfo == nullptr) continue;
                for (const auto& base : classInfo->bases)
                {
                    if (base.canonicalType == referent)
                    {
                        sameReferent = true;
                        return false;
                    }
                    pending.push_back(base.name);
                }
            }
            return true;
        };

        auto isNullptrArgument = [&](size_t index) {
            if (argVars == nullptr || index >= argVars->size()) return false;
            const NamedVariable& arg = (*argVars)[index];
            if (IsCxxNullTypedArgument(arg)) return true;
            return !arg.TypeAndValue.Pointer && arg.TypeAndValue.TypeName.empty()
                && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary);
        };
        // `std::nullptr_t` maps to `void*`; only the harvested spelling tells the two apart.
        // Kind: 0 not nullptr_t, 1 by value (any top-level cv), 2 binds a prvalue exactly, 3 other ref.
        auto spelledNullptrT = [&](const CxxClassInfo::Structor& c, size_t paramIndex) {
            auto record = cxxRecordEntries_.find(typeName);
            if (record == cxxRecordEntries_.end()) return 0;
            for (const auto& member : Pin(record->second.members))
                if (member.linkageName == c.linkageName && paramIndex < member.paramTypes.size()
                    && member.paramTypes.size() == c.params.size())
                {
                    std::string spelled = SqueezeCxxSpelling(member.paramTypes[paramIndex]);
                    const bool rvalueRef = spelled.ends_with("&&");
                    const bool reference = spelled.ends_with('&');
                    while (spelled.ends_with('&')) spelled.pop_back();
                    bool isConst = false, isVolatile = false;
                    for (bool again = true; again;)
                    {
                        again = false;
                        if (spelled.starts_with("const")) { spelled.erase(0, 5); isConst = again = true; }
                        if (spelled.ends_with("const")) { spelled.resize(spelled.size() - 5); isConst = again = true; }
                        if (spelled.starts_with("volatile")) { spelled.erase(0, 8); isVolatile = again = true; }
                        if (spelled.ends_with("volatile")) { spelled.resize(spelled.size() - 8); isVolatile = again = true; }
                    }
                    if (spelled.starts_with("::")) spelled.erase(0, 2);
                    if (spelled != "std::nullptr_t" && spelled != "nullptr_t"
                        && spelled != "decltype(nullptr)")
                        return 0;
                    if (!reference) return 1;
                    // A prvalue binds any rvalue reference, or a const non-volatile lvalue reference.
                    return rvalueRef || (isConst && !isVolatile) ? 2 : 3;
                }
            return 0;
        };

        const CxxClassInfo::Structor* found = nullptr;
        size_t candidates = 0;
        auto sameBoundaryType = [](const TypeAndValue& a, const TypeAndValue& b) {
            return a.TypeName == b.TypeName && a.Pointer == b.Pointer
                && a.ElemPointer == b.ElemPointer && a.PointerDepth == b.PointerDepth
                && a.IsFunctionPointer == b.IsFunctionPointer && a.IsAlias == b.IsAlias
                && a.IsMove == b.IsMove && a.IsRvalueRef == b.IsRvalueRef
                && (!a.Pointer || (a.PointeeConstMask() == b.PointeeConstMask()
                    && a.CxxVolatileMask == b.CxxVolatileMask
                    && a.IsCxxPointeeVolatile == b.IsCxxPointeeVolatile));
        };
        auto sameBoundarySpelling = [&](const TypeAndValue& a, const TypeAndValue& b,
                                        const FunctionSymbol& aSymbol,
                                        const FunctionSymbol& bSymbol, size_t index) {
            if (!sameBoundaryType(a, b)) return false;
            const int depth = std::max(a.ValuePointerDepth(), b.ValuePointerDepth());
            if (a.Pointer && depth >= 2)
            {
                const std::string aSpelling = CxxReferenceParameterSpelling(aSymbol, index);
                const std::string bSpelling = CxxReferenceParameterSpelling(bSymbol, index);
                if (!aSpelling.empty() && !bSpelling.empty())
                    return CxxSpellingPointeeConstMask(aSpelling, depth)
                            == CxxSpellingPointeeConstMask(bSpelling, depth)
                        && CxxSpellingVolatileMask(aSpelling) == CxxSpellingVolatileMask(bSpelling);
            }
            return true;
        };
        size_t foundExact = 0;
        size_t foundPromotion = 0;
        size_t foundReferencePreference = 0;
        std::string referenceRejection;
        auto referenceParameterName = [](const TypeAndValue& param, size_t index) {
            return param.VariableName.empty()
                ? std::format("parameter {}", index + 1) : param.VariableName;
        };
        auto referencePreference = [](const TypeAndValue& param, bool rvalue) {
            if (!param.Pointer) return size_t(0);
            if (param.IsRvalueRef) return rvalue ? size_t(2) : size_t(0);
            if (!param.IsAlias) return size_t(0);
            return param.CxxConstRef() ? size_t(1) : (rvalue ? size_t(0) : size_t(2));
        };
        struct Viable
        {
            const CxxClassInfo::Structor* ctor;
            size_t exact;
            size_t promotion;
            size_t referencePreference;
            bool blocked;
            bool numeric;   // blocked by an integer <-> floating argument, not by a default
            std::vector<CxxConversionRank> ranks;
            bool ranked;
            bool deletedSlice = false;   // blocked by a by-value base whose copy constructor is deleted
        };
        std::vector<Viable> viable;
        std::string blockedWhy;
        // A tie is only final once every candidate has been seen: a later exact match wins.
        bool ambiguous = false;
        std::vector<const CxxClassInfo::Structor*> tied;   // the equal-rank candidates, for the note
        for (const auto& c : info->constructors)
        {
            // Fewer arguments than parameters is fine when every omitted one has a constant
            // default (`parser(size_t max_capacity = DEFAULT_MAX_CAPACITY)` called as `parser()`).
            if (c.params.size() < argTypes.size() + 1) continue;
            // C++ offers only NON-explicit constructors as the one implicit user-defined
            // conversion; an explicit one stays reachable through the spelled form `T(x)`.
            if (!allowExplicit && c.isExplicit) continue;
            const size_t omitted = c.params.size() - argTypes.size() - 1;
            // A candidate whose omitted defaults are not constants cannot be CALLED here, but C++
            // still ranks it: it is kept as `blocked` so a better one is refused, not skipped.
            const bool blocked = omitted != 0 && !CxxConstantDefaultsFrom(c, argTypes.size() + 1)
                && !const_cast<LLVMBackend*>(this)->CxxCtorDefaultsDirect(typeName, c, argTypes.size() + 1);
            if (blocked)
            {
                // Viable in C++ only when EVERY omitted parameter has some default at all.
                bool everyDefaulted = c.defaultArgs.size() == c.params.size();
                for (size_t i = argTypes.size() + 1; everyDefaulted && i < c.params.size(); ++i)
                    everyDefaulted = !c.defaultArgs[i].kind.empty();
                if (!everyDefaulted) continue;
            }
            if (!blocked) ++candidates;
            bool softRefused = false;
            bool deletedSlice = false;   // a by-value base slice whose base copy constructor is deleted
            bool ok = true;
            size_t exact = 0;
            size_t promotion = 0;
            size_t currentReferencePreference = 0;
            FunctionSymbol candidateSymbol;
            candidateSymbol.IsCxx = true;
            candidateSymbol.IsMethod = true;
            candidateSymbol.UniqueName = c.linkageName;
            candidateSymbol.Parameters = c.params;
            for (size_t i = 0; i < argTypes.size(); ++i)
            {
                const auto& want = c.params[i + 1];
                // RAWREF: the call routes' predicate; a `T*` binds no class reference parameter.
                if (argVars != nullptr && i < argVars->size()
                    && IsCxxRawPointerToClassReference((*argVars)[i], want))
                { ok = false; break; }
                if (argVars != nullptr && i < argVars->size())
                {
                    FunctionSymbol spelledCtor;
                    spelledCtor.IsCxx = true;
                    spelledCtor.UniqueName = c.linkageName;
                    const std::string spelling = CxxReferenceParameterSpelling(spelledCtor, i + 1);
                    if (SqueezeCxxSpelling(spelling).find("(*)[") != std::string::npos
                        && !IsCxxFixedArrayArgument((*argVars)[i]))
                    { ok = false; break; }
                }
                TypeAndValue got = argTypes[i];
                if (argVars != nullptr && i < argVars->size()
                    && IsCxxFixedArrayArgument((*argVars)[i]))
                    got = CxxFixedArrayDecayType((*argVars)[i]);
                // A loaded multi-level primitive pointer records its pointee only as the source name.
                if (argVars != nullptr && i < argVars->size() && got.TypeName.empty()
                    && got.ValuePointerDepth() >= 2 && want.PointeeConstMask() == got.PointeeConstMask())
                {
                    FunctionSymbol spelledCtor;
                    spelledCtor.IsCxx = true;
                    spelledCtor.UniqueName = c.linkageName;
                    if (!got.IsCxxPointeeVolatile && !got.CxxSpelledCvrQualifier)
                        got.TypeName = (*argVars)[i].InferSourceTypeName;
                }
                if (argVars != nullptr && i < argVars->size())
                {
                    const NamedVariable& argument = (*argVars)[i];
                    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(argument.Primary);
                    if (argument.IsStringLiteral
                        || (constant != nullptr && IsStringLiteralConstant(constant)))
                        got.SetPointeeConstBit(true);
                }
                // A `T (&)[N]` parameter binds only an array: never a null constant or a named
                // pointer variable (both reach it as a plain pointer).
                if (argVars != nullptr && i < argVars->size())
                {
                    const NamedVariable& argument = (*argVars)[i];
                    FunctionSymbol spelledCtor;
                    spelledCtor.IsCxx = true;
                    spelledCtor.UniqueName = c.linkageName;
                    const bool namedPointer = argument.TypeAndValue.Pointer && !argument.IsStringLiteral
                        && !IsCxxFixedArrayArgument(argument) && !argument.TypeAndValue.IsArrayView
                        && argument.Storage != nullptr && !argument.IsRvalue;
                    if ((isNullptrArgument(i) || IsNullPointerConstantArgument(argument, true) || namedPointer)
                        && CxxArrayReferenceSpelling(spelledCtor, i + 1))
                    {
                        ok = false;
                        break;
                    }
                }
                // A bare `nullptr` has no CFlat type: it binds a by-value pointer or function
                // pointer (a null pointer conversion), or exactly a `std::nullptr_t` by value or
                // by const lvalue reference, and nothing else.
                if (isNullptrArgument(i))
                {
                    const int nullptrKind = spelledNullptrT(c, i + 1);
                    if (nullptrKind == 2) { ++exact; continue; }
                    // A named std::nullptr_t is an lvalue: it binds `nullptr_t&` too.
                    if (nullptrKind == 3 && (*argVars)[i].TypeAndValue.IsCxxNullptrT
                        && (*argVars)[i].Storage != nullptr) { ++exact; continue; }
                    if ((!want.Pointer && !want.IsFunctionPointer) || want.IsAlias
                        || want.IsRvalueRef || want.IsCxxRefToPointer)
                    { ok = false; break; }
                    if (nullptrKind == 1) ++exact;
                    continue;
                }
                // std::nullptr_t is represented by void*, but a pointer object is not a null
                // pointer constant. Preserve an actual nullptr_t variable; reject other pointers.
                if (spelledNullptrT(c, i + 1) != 0
                    && argVars != nullptr && i < argVars->size()
                    && ((*argVars)[i].TypeAndValue.Pointer
                        || (*argVars)[i].TypeAndValue.IsFunctionPointer)
                    && !(*argVars)[i].TypeAndValue.IsCxxNullptrT)
                {
                    ok = false;
                    break;
                }
                if (want.IsFunctionPointer && !got.IsFunctionPointer && got.IsInteger() != -1)
                {
                    const bool nullPointerConstant = argVars != nullptr && i < argVars->size()
                        && IsNullPointerConstantArgument((*argVars)[i], true);
                    if (!nullPointerConstant)
                    {
                        if (!blocked && !softRefused) rejectedIntegerFunctionPointer = true;
                        ok = false;
                        break;
                    }
                }
                // FNREFCTOR: a C++ `R (&)(A)` parameter takes the FNREFARG whitelist only (a named function is an lvalue).
                const bool cxxFnRefParameter = want.IsFunctionPointer && (want.IsAlias || want.IsRvalueRef)
                    && !want.CxxConstRef() && i + 1 < c.paramSpellings.size()
                    && CxxBraceFieldIsFunctionReference(c.paramSpellings[i + 1]);
                const bool rvalue = argumentIsRvalue(i);
                // `R (&&)(A)` takes the same whitelist as `R (&)(A)`: a function is an lvalue either way.
                if (cxxFnRefParameter && (argVars == nullptr || i >= argVars->size()
                        || !IsCxxFunctionReferenceArgument((*argVars)[i])))
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition && referenceRejection.empty())
                        referenceRejection = "cannot bind a C++ function reference to a function pointer value; "
                            "use a named function";
                    ok = false;
                    break;
                }
                if (want.Pointer && want.IsRvalueRef && argVars != nullptr
                    && i < argVars->size()
                    && CxxPointerRvalueReferenceDropsConst(candidateSymbol, i + 1, (*argVars)[i]) == 2)
                { ok = false; break; }
                const bool functionPointerValue = got.IsFunctionPointer
                    || got.TypeName == "__c_fn_ptr" || !got.Rare.get().FuncPtrReturnTypeName.empty();
                const bool functionPointerToInteger = functionPointerValue && !want.Pointer
                    && want.TypeName != "bool" && want.IsInteger() != -1;
                if (functionPointerToInteger)
                {
                    rejectedFunctionPointerToInteger = true;
                    if (rejectedFunctionPointerIntegerParameter == 0)
                    {
                        rejectedFunctionPointerIntegerParameter = i + 1;
                        rejectedFunctionPointerIntegerType = want.TypeName;
                    }
                }
                const bool constClassArgument = argVars != nullptr && i < argVars->size()
                    && !got.Pointer && CxxConstReceiverKind((*argVars)[i]) != 0;
                const bool mutableClassReference = want.Pointer
                    && (want.IsAlias || want.IsRvalueRef) && !want.CxxConstRef()
                    && !want.ElemPointer && isForeignClass(want.TypeName);
                // LVPAREN: a const scalar lvalue (or its `move`) is no candidate for a mutable `T&` / `T&&`
                // ([dcl.init.ref] 5); clang ranks the const-keeping overload instead.
                if (argVars != nullptr && i < argVars->size()
                    && CxxScalarReferenceDropsConst(candidateSymbol, i + 1, (*argVars)[i]))
                { ok = false; break; }
                if (constClassArgument && mutableClassReference)
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition
                        && referenceRejection.empty())
                        referenceRejection = "const class object cannot bind a non-const class reference";
                    ok = false;
                    break;
                }
                const bool originalFunctionPointer = argVars != nullptr && i < argVars->size()
                    && (*argVars)[i].HasOriginalArgumentType
            && (*argVars)[i].OriginalArgumentType.get().IsFunctionPointer;
                const bool constFunctionPointerLvalue = argVars != nullptr
                    && i < argVars->size() && !rvalue
                    && (got.IsFunctionPointer || originalFunctionPointer)
                    && CxxConstReceiverKind((*argVars)[i]) != 0;
                if (constFunctionPointerLvalue && want.IsFunctionPointer && want.IsAlias
                    && !want.CxxConstRef() && !want.IsRvalueRef)
                {
                    ok = false;
                    break;
                }
                bool sameOpaqueReferent = false;
                const bool opaqueReferentMismatchForArgument = opaqueReferentMismatch(
                    c, i + 1, want, got, sameOpaqueReferent);
                const bool samePointerReferenceReferent
                    = (want.IsCxxRefToPointer || want.IsRvalueRef)
                    && want.TypeName == got.TypeName && want.Pointer && got.Pointer
                    && want.ElemPointer == got.ElemPointer;
                const bool sameReferenceReferent = ((want.TypeName == got.TypeName
                    || sameForeignClass(want.TypeName, got.TypeName))
                    && ((want.ElemPointer && want.Pointer && got.Pointer)
                        || (!want.ElemPointer && !got.Pointer)))
                    || samePointerReferenceReferent
                    || sameOpaqueReferent
                    || scalarRvalueReference(want, got, rvalue);
                if (sameReferenceReferent
                    && want.Pointer && want.IsRvalueRef && !rvalue && !cxxFnRefParameter)
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition && referenceRejection.empty())
                        referenceRejection = std::format(
                            "constructor '{}' parameter '{}' is an rvalue reference; "
                            "pass 'move <argument>' or a temporary value",
                            typeName, referenceParameterName(want, i));
                    ok = false;
                    break;
                }
                // Volatile / restrict added at a level not under const: the call rule (clang [conv.qual]).
                if (got.Pointer && want.ValuePointerDepth() >= 2)
                {
                    FunctionSymbol ctorSym;
                    ctorSym.IsCxx = true;
                    ctorSym.IsMethod = true;
                    ctorSym.UniqueName = c.linkageName;
                    ctorSym.Parameters = c.params;
                    const bool argConst = argVars != nullptr && i < argVars->size()
                        && CxxArgumentPointeeConst((*argVars)[i]);
                    if (CxxDeepCvrAddRefused(got, got.PointeeConstMask() | (argConst ? 1u : 0u), want,
                            CxxReferenceParameterSpelling(ctorSym, i + 1)))
                    {
                        ok = false;
                        break;
                    }
                }
                // A const record pointer never binds a mutable pointer parameter (clang rule).
                if (CxxRecordPointeeConstRelation(got, want) == CxxPointeeConstRelation::Drops)
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition && referenceRejection.empty())
                        referenceRejection = std::format(
                            "constructor '{}' parameter '{}' is a mutable C++ pointer and "
                            "argument {} points to a const C++ object, so the parameter could "
                            "write through read-only storage",
                            typeName, referenceParameterName(want, i), i + 1);
                    ok = false;
                    break;
                }
                if (want.IsCxxRefToPointer && !want.CxxConstRef() && !want.IsRvalueRef
                    && got.Pointer && argVars != nullptr && i < argVars->size()
                    && CxxPointerReferenceNeedsConversion((*argVars)[i], want))
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition
                        && referenceRejection.empty())
                    {
                        const uint32_t sourceMask = got.PointeeConstMask();
                        const uint32_t targetMask = want.PointeeConstMask();
                        const bool addsConst = sourceMask != targetMask
                            && (sourceMask | targetMask) == targetMask;
                        referenceRejection = addsConst
                            ? "cannot bind a pointer whose pointee const would need to be added"
                            : "cannot bind a pointer conversion to a non-const reference to a pointer";
                    }
                    ok = false;
                    break;
                }
                if (sameReferenceReferent && want.Pointer
                    && (want.IsAlias || want.IsCxxRefToPointer)
                    && !want.IsRvalueRef && !want.CxxConstRef()
                    && rvalue && !cxxFnRefParameter)
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition && referenceRejection.empty())
                        referenceRejection = std::format(
                            "constructor '{}' parameter '{}' is a non-const lvalue "
                            "reference and cannot bind an rvalue; pass an lvalue",
                            typeName, referenceParameterName(want, i));
                    ok = false;
                    break;
                }
                if (want.IsFunctionPointer && want.IsAlias && !want.CxxConstRef()
                    && argVars != nullptr && i < argVars->size()
                    && (*argVars)[i].Storage == nullptr
                    && !(*argVars)[i].CallerName.empty() && !cxxFnRefParameter)
                {
                    if (!blocked && !softRefused && !c.needsLocalDefinition
                        && referenceRejection.empty())
                        referenceRejection = std::format(
                            "constructor '{}' parameter '{}' is a non-const lvalue reference "
                            "and cannot bind an rvalue; pass an lvalue",
                            typeName, referenceParameterName(want, i));
                    ok = false;
                    break;
                }
                // Ruling (MIX18): a converted scalar binds a temporary; by-value and T&& tie (clang: by-value
                // vs T&& is ambiguous), both beat const T&. Standard rank (promotion) is compared first.
                const auto scalarTarget = [&](const TypeAndValue& t) {
                    return !t.ElemPointer && !IsCxxRecord(t.TypeName) && !t.IsScopedEnum
                        && (t.IsInteger() != -1 || t.IsFloatingPoint() != -1);
                };
                const bool convertedScalar = allowNumericConversions && scalarTarget(want)
                    && scalarTarget(got) && !got.Pointer && want.TypeName != got.TypeName
                    && (!want.Pointer || (want.IsAlias && !want.IsCxxRefToPointer)
                        || (want.IsRvalueRef && !want.IsCxxRefToPointer));
                if (convertedScalar && IsCxxPromotionTo(got.TypeName, want.TypeName))
                    ++promotion;
                if (convertedScalar && !want.Pointer)
                    currentReferencePreference += 1;
                else if (convertedScalar && want.IsRvalueRef)
                    currentReferencePreference += 1;
                else if (convertedScalar && want.CxxConstRef())
                    currentReferencePreference += 0;
                // An exact scalar `const T&` ties a by-value `T` (both identity): clang finds no best.
                else if (scalarTarget(want) && scalarTarget(got) && want.Pointer && want.CxxConstRef()
                    && want.TypeName == got.TypeName && !got.Pointer)
                    currentReferencePreference += 0;
                else
                    currentReferencePreference += referencePreference(want, rvalue);
                if (want.TypeName == got.TypeName
                    && (want.Pointer == got.Pointer
                        || (allowNumericConversions && want.Pointer && !got.Pointer)))
                    ++exact;
                const bool lambdaLiteralIsCaptureless = argVars != nullptr
                    && i < argVars->size() && (*argVars)[i].Storage == nullptr
                    && (*argVars)[i].RareFields.get().LambdaCaptureNames.empty()
                    && (*argVars)[i].RareFields.get().LambdaReferenceCaptureNames.empty();
                if (got.TypeName == "__closure_fat_ptr" && want.IsFunctionPointer
                    && want.IsThinFnPtr() && !lambdaLiteralIsCaptureless)
                {
                    if (blocked || softRefused) { ok = false; break; }
                    why = "a capturing closure cannot be passed to C++; pass a plain function";
                    return nullptr;
                }
                if (c.isMoveCtor && !got.IsMove) { ok = false; break; }
                if (c.isCopyCtor && got.IsMove) { ok = false; break; }
                bool sameType = want.TypeName == got.TypeName;
                if (!sameType && IsStdFunctionSpecialization(typeName)
                    && IsStdFunctionSpecialization(got.TypeName))
                    sameType = true;
                bool copyRef = (c.isCopyCtor || c.isMoveCtor) && sameType;
                const bool scalarRvalueRef = scalarRvalueReference(want, got, rvalue);
                if (argVars != nullptr && i < argVars->size()
                    && NamedFunctionArgMismatches((*argVars)[i], want))
                { ok = false; break; }
                // A function name arrives typed with its own signature, which the scalar `D&&`
                // rule would not look at: it binds a C++ function pointer only when it matches.
                if (want.IsFunctionPointer && argVars != nullptr && i < argVars->size()
                    && !(*argVars)[i].CallerName.empty() && (*argVars)[i].Storage == nullptr
                    && IsNamedFunctionValue((*argVars)[i])
                    && !(*argVars)[i].TypeAndValue.Pointer
                    && !(*argVars)[i].TypeAndValue.Rare.get().FuncPtrReturnTypeName.empty()
                    && FuncPtrSignaturesProvablyDiffer(want, (*argVars)[i].TypeAndValue))
                { ok = false; break; }
                // A named function (possibly an overload set) binds only through the overload whose
                // signature matches; EmitCxxStructorCall forms the callback from that same overload.
                bool namedFunctionMatches = false;
                if (argVars != nullptr && i < argVars->size()
                    && !(*argVars)[i].CallerName.empty()
                    && (*argVars)[i].Storage == nullptr && want.IsFunctionPointer
                    && IsNamedFunctionValue((*argVars)[i]))
                {
                    if (NamedFunctionOverloadForFuncPtr((*argVars)[i].CallerName, want) == nullptr)
                    { ok = false; break; }
                    namedFunctionMatches = true;
                }
                // A null pointer constant binds a scalar `const T&` / `T&&` parameter (clang materializes
                // the referent). Identity-proven, so the numeric gate below does not apply; `T&` never does.
                const bool nullScalarReference = argVars != nullptr && i < argVars->size()
                    && want.Pointer && (want.IsRvalueRef || want.CxxConstRef())
                    && !want.ElemPointer && !want.IsCxxRefToPointer && want.IsInteger() != -1
                    && !got.Pointer && IsNullPointerConstantArgument((*argVars)[i], true);
                bool fixedArrayPointerParam = false;
                if (argVars != nullptr && i < argVars->size()
                    && IsCxxFixedArrayArgument((*argVars)[i]) && want.Pointer
                    && !want.IsCxxRefToPointer && !want.IsFunctionPointer)
                {
                    FunctionSymbol spelledCtor;
                    spelledCtor.IsCxx = true;
                    spelledCtor.UniqueName = c.linkageName;
                    fixedArrayPointerParam = !CxxArrayReferenceSpelling(spelledCtor, i + 1);
                }
                // The ctor parameter's written spelling carries the volatile levels; the TypeAndValue does not.
                const std::string paramSpelling = i + 1 < c.paramSpellings.size() ? c.paramSpellings[i + 1] : std::string();
                const bool compatibleArg = namedFunctionMatches || nullScalarReference
                    || (fixedArrayPointerParam
                        ? fixedArrayPointerCompatible(c, i + 1, want, (*argVars)[i])
                        : compatible(want, got) && !CxxCtorParamDropsVolatile(got, want, paramSpelling));
                // `&object` proves depth 1: it never binds a `T**` constructor parameter (clang).
                if (compatibleArg && argVars != nullptr && i < argVars->size() && !want.IsCxxRefToPointer
                    && !(want.IsRvalueRef && want.ElemPointer)
                    && (*argVars)[i].AddressOfObjectDepthRefuses(want))
                    { ok = false; break; }
                // The slice ties like any by-value base, but refuses when C++ picks it.
                if (compatibleArg && !want.Pointer && !got.Pointer && want.TypeName != got.TypeName
                    && IsCxxRecord(want.TypeName) && IsCxxDerivedToBaseValue(got, want, nullptr))
                    if (const CxxClassInfo* baseInfo = GetCxxClassInfo(want.TypeName);
                        baseInfo != nullptr && baseInfo->hasDeletedCopyCtor)
                        deletedSlice = true;
                if (!copyRef && !scalarRvalueRef && !compatibleArg)
                {
                    // An integer <-> floating argument is refused as a CALL here, but C++ still
                    // ranks that overload: keep it as `blocked` so ranking can see it.
                    const bool numericMismatch = !allowNumericConversions
                        && !want.Pointer && !got.Pointer && !want.IsAlias && !want.IsRvalueRef
                        && ((want.IsFloatingPoint() != -1
                                && (got.IsInteger() != -1 || enumBackingTypes.count(got.TypeName) != 0))
                            || (want.IsInteger() != -1 && got.IsFloatingPoint() != -1))
                        && dataStructures.count(want.TypeName) == 0
                        && dataStructures.count(got.TypeName) == 0;
                    if (!numericMismatch) { ok = false; break; }
                    softRefused = true;
                    continue;
                }
                // No implicit integer -> enum conversion; needs the argument to prove it.
                if (argVars != nullptr && i < argVars->size()
                    && CxxEnumParameterRefusesArgument((*argVars)[i], got, want))
                { ok = false; break; }
                if (!copyRef && opaqueReferentMismatchForArgument)
                { ok = false; break; }
                // A class pointer parameter bound as `void*` takes only that class or a derived one.
                if (std::string spelledBase; bool bySpelling = want.Pointer && got.Pointer)
                    if (CxxSpelledClassPointerRelation(
                            CxxStructorReferentSpelling(typeName, c.linkageName, i + 1,
                                                        c.params.size()),
                            want, got, spelledBase, bySpelling)
                        == CxxSpelledParamRelation::Unrelated)
                    { ok = false; break; }
                // A reference to a PRIMITIVE needs an ADDRESSABLE argument: a literal has none,
                // and binding one would hand the callee a pointer into a dead temporary.
                if (want.Pointer && !got.Pointer && (want.IsAlias || want.IsRvalueRef)
                    && !want.ElemPointer && !isForeignClass(want.TypeName)
                    && argVars != nullptr && i < argVars->size()
                    && (*argVars)[i].Storage == nullptr)
                {
                    // A const reference and an rvalue reference both materialize a temporary, and
                    // so does an lvalue whose address the front end did not keep. Only a PROVEN
                    // rvalue is refused by a non-const lvalue reference.
                    if (!want.CxxConstRef() && !want.IsRvalueRef && rvalue && !cxxFnRefParameter)
                    {
                        if (!blocked && !softRefused && !c.needsLocalDefinition && referenceRejection.empty())
                            referenceRejection = std::format(
                                "constructor '{}' parameter '{}' is a non-const lvalue "
                                "reference and cannot bind an rvalue; pass an lvalue",
                                typeName, referenceParameterName(want, i));
                        ok = false;
                        break;
                    }
                }
            }
            if (!ok) continue;
            if (verbose)
            {
                std::string shape;
                for (size_t i = 1; i < c.params.size(); ++i)
                    shape += (i > 1 ? ", " : "") + c.params[i].TypeName + (c.params[i].Pointer ? "*" : "");
                std::string got;
                for (const auto& a : argTypes) got += (got.empty() ? "" : ", ") + a.TypeName + (a.Pointer ? "*" : "");
                std::cout << std::format("[verbose]   ctor candidate {}({}) for ({}): exact={} omitted={} linkage={} blocked={}\n",
                                         typeName, shape, got, exact, omitted, c.linkageName, blocked || softRefused);
            }
            viable.push_back({ &c, exact, promotion, currentReferencePreference,
                               blocked || softRefused || deletedSlice, softRefused, {}, false, deletedSlice });
        }
        // Legacy pick over `pool` (in declaration order). C++ ranks only the PASSED arguments:
        // more exactly-typed parameters beat same-family conversions (`format_int(42)` picks the int
        // constructor over unsigned and long long), then reference binding; filled-in defaults only
        // break what is left, and only where per-argument ranking could not judge the pair.
        auto legacyPick = [&](const std::vector<const Viable*>& pool) {
            found = nullptr; ambiguous = false; tied.clear();
            for (const Viable* v : pool)
            {
                const auto& c = *v->ctor;
                auto take = [&] {
                    found = &c; foundExact = v->exact;
                    foundPromotion = v->promotion;
                    foundReferencePreference = v->referencePreference;
                    ambiguous = false; tied.clear();
                };
                if (found == nullptr) { take(); continue; }
                if (v->exact < foundExact) continue;
                if (v->exact > foundExact) { take(); continue; }
                // A summed promotion count only equals the per-argument [over.ics.rank] verdict for one
                // argument; crossed multi-argument promotions stay with the remaining tie-breaks (ambiguous).
                if (argTypes.size() == 1 && v->promotion < foundPromotion) continue;
                if (argTypes.size() == 1 && v->promotion > foundPromotion) { take(); continue; }
                if (v->referencePreference < foundReferencePreference) continue;
                if (v->referencePreference > foundReferencePreference) { take(); continue; }
                bool sameShape = c.params.size() == found->params.size();
                FunctionSymbol cSpelled;
                cSpelled.IsCxx = true;
                cSpelled.UniqueName = c.linkageName;
                FunctionSymbol foundSpelled = cSpelled;
                foundSpelled.UniqueName = found->linkageName;
                // `const E (&)[N]` and `const E *` map alike; only the spelling separates them.
                for (size_t i = 0; sameShape && i < c.params.size(); ++i)
                    sameShape = sameBoundarySpelling(c.params[i], found->params[i],
                                                      cSpelled, foundSpelled, i)
                        && CxxArrayReferenceSpelling(cSpelled, i) == CxxArrayReferenceSpelling(foundSpelled, i);
                if (!sameShape)
                {
                    ambiguous = true;
                    if (tied.empty()) tied.push_back(found);
                    tied.push_back(&c);
                }
            }
        };
        {
            // A synthesized `__cflat_*` constructor (an implicit default ctor for a defaulted
            // declaration) stands for a blocked candidate: clang already resolved it.
            if (std::any_of(viable.begin(), viable.end(), [](const Viable& v) {
                    return !v.blocked && v.ctor->linkageName.starts_with("__cflat_"); }))
                std::erase_if(viable, [](const Viable& v) { return v.blocked; });
            std::vector<const Viable*> pool;
            for (const Viable& v : viable)
                if (!v.blocked) pool.push_back(&v);
            /*
             * [over.match.best] per argument, through the same conversion-sequence ranking the
             * free-function and method path uses: a candidate no worse everywhere and better
             * somewhere removes the other, and survivors no argument tells apart are ambiguous
             * (an omitted default is NOT a tie-breaker). Pairs the ranking cannot judge (a
             * non-const reference, an rvalue reference, a scalar-to-class) keep the legacy pick.
             */
            if (viable.size() > 1 && argVars != nullptr && argVars->size() == argTypes.size())
            {
                auto* self = const_cast<LLVMBackend*>(this);
                for (Viable& v : viable)
                {
                    FunctionSymbol sym;
                    sym.IsCxx = true;
                    sym.IsMethod = true;
                    sym.UniqueName = v.ctor->linkageName;
                    sym.Parameters = v.ctor->params;
                    sym.Parameters[0].VariableName = "this";
                    sym.Parameters[0].TypeName = typeName;
                    std::vector<NamedVariable> args(1);
                    args[0].TypeAndValue.TypeName = typeName;
                    args.insert(args.end(), argVars->begin(), argVars->end());
                    std::vector<CxxConversionRank> ranks = self->RankCxxConversionSequences(args, sym);
                    ranks.erase(ranks.begin());   // the implicit object is common to every candidate
                    for (size_t i = 0; i < argTypes.size() && i < ranks.size(); ++i)
                    {
                        if (!isNullptrArgument(i)) continue;
                        // nullptr: exactly a spelled std::nullptr_t (0), else a null pointer
                        // conversion to a by-value pointer or function pointer (conversion, 2).
                        const int kind = spelledNullptrT(*v.ctor, i + 1);
                        const auto& want = v.ctor->params[i + 1];
                        CxxConversionRank fresh;
                        if (kind == 1 || kind == 2) fresh.rank = 0;
                        else if ((want.Pointer || want.IsFunctionPointer) && !want.IsAlias
                                 && !want.IsRvalueRef && !want.IsCxxRefToPointer
                                 && !self->CxxArrayReferenceSpelling(sym, i + 1)) fresh.rank = 2;
                        else continue;
                        fresh.cxxViable = true;
                        fresh.from = "nullptr";
                        ranks[i] = fresh;
                    }
                    v.ranks = std::move(ranks);
                    v.ranked = true;
                }
                {
                    std::vector<std::vector<CxxConversionRank>*> rankedCtors;
                    for (Viable& v : viable)
                        if (v.ranked) rankedCtors.push_back(&v.ranks);
                    PreferCxxDeepPointerExact(rankedCtors);
                }
                auto fullyRanked = [](const Viable& v) {
                    return v.ranked && std::none_of(v.ranks.begin(), v.ranks.end(),
                        [](const CxxConversionRank& r) { return r.rank < 0; });
                };
                std::set<const Viable*> dominated;
                for (const Viable& x : viable)
                    for (const Viable& y : viable)
                    {
                        bool crossing = false;
                        if (&x == &y) continue;
                        if (CompareCxxConversionRanks(x.ranks, y.ranks, crossing) == -1)
                            dominated.insert(&y);
                    }
                std::vector<const Viable*> survivors;
                for (const Viable& v : viable)
                    if (dominated.count(&v) == 0) survivors.push_back(&v);
                bool allJudged = !survivors.empty();
                for (const Viable* v : survivors) allJudged = allJudged && fullyRanked(*v);
                // The one C++ would call cannot be called from here: pick nothing, and say why
                // (a caller may still hand the whole call to clang).
                bool refusedByBlocked = false;
                if (allJudged)
                    for (const Viable* v : survivors)
                        if (v->blocked && !refusedByBlocked)
                        {
                            refusedByBlocked = true;
                            std::string shape = DisplayCxxClassName(typeName) + "(";
                            for (size_t i = 1; i < v->ctor->params.size(); ++i)
                            {
                                if (i > 1) shape += ", ";
                                shape += v->ctor->params[i].TypeName;
                                if (v->ctor->params[i].Pointer)
                                    shape += v->ctor->params[i].IsAlias ? "&" : "*";
                            }
                            blockedWhy = "the overload C++ selects, " + shape + "), "
                                + (v->deletedSlice ? "takes a by-value base class whose copy constructor is deleted"
                                   : v->numeric ? "needs an implicit integer <-> floating conversion"
                                                : "has a default argument that is not a constant");
                        }
                if (refusedByBlocked) pool.clear();
                else if (!survivors.empty())
                {
                    pool.clear();
                    for (const Viable* v : survivors)
                        if (!v->blocked) pool.push_back(v);
                }
                // Distinct declarations no argument separates: C++ finds no best function.
                std::vector<const Viable*> distinct;
                for (const Viable* v : pool)
                {
                    bool duplicate = false;
                    for (const Viable* d : distinct)
                    {
                        bool same = d->ctor->params.size() == v->ctor->params.size();
                        FunctionSymbol dSpelled;
                        dSpelled.IsCxx = true;
                        dSpelled.UniqueName = d->ctor->linkageName;
                        FunctionSymbol vSpelled = dSpelled;
                        vSpelled.UniqueName = v->ctor->linkageName;
                        // `const E (&)[N]` and `const E *` map alike; only the spelling separates them.
                        for (size_t i = 0; same && i < v->ctor->params.size(); ++i)
                            same = sameBoundarySpelling(d->ctor->params[i], v->ctor->params[i],
                                                        dSpelled, vSpelled, i)
                                && CxxArrayReferenceSpelling(dSpelled, i) == CxxArrayReferenceSpelling(vSpelled, i);
                        duplicate = duplicate || same;
                    }
                    if (!duplicate) distinct.push_back(v);
                }
                auto referenceMix = [](const CxxClassInfo::Structor& x, const CxxClassInfo::Structor& y) {
                    for (size_t k = 1; k < x.params.size() && k < y.params.size(); ++k)
                        if ((x.params[k].IsAlias || x.params[k].IsRvalueRef)
                            != (y.params[k].IsAlias || y.params[k].IsRvalueRef))
                            return true;
                    return false;
                };
                // [over.ics.rank] breaks a tie by reference binding only between two reference
                // parameters. A by-value parameter against a reference one stays tied only when
                // each such position binds an lvalue of exactly the referent type (clang: `Amb(const
                // V&)` with `Amb(V)` is ambiguous for an lvalue V). A materialized temporary keeps
                // the legacy pick, which takes the by-value parameter (ruling, Overloads ~4528).
                auto exactLvalueMixes = [&](const Viable& dx, const Viable& dy) {
                    const CxxClassInfo::Structor& x = *dx.ctor;
                    const CxxClassInfo::Structor& y = *dy.ctor;
                    for (size_t k = 1; k < x.params.size() && k < y.params.size(); ++k)
                    {
                        const bool xRef = x.params[k].IsAlias || x.params[k].IsRvalueRef;
                        const bool yRef = y.params[k].IsAlias || y.params[k].IsRvalueRef;
                        if (xRef == yRef) continue;
                        const size_t i = k - 1;
                        if (argVars == nullptr || i >= argVars->size()) return false;
                        const NamedVariable& arg = (*argVars)[i];
                        // A class prvalue or xvalue of the parameter's own class ties too (clang: the same
                        // identity bind); a scalar temporary keeps the legacy pick.
                        const bool classRvalue = argumentIsRvalue(i) && IsCxxRecord(arg.TypeAndValue.TypeName);
                        if (arg.TypeAndValue.Pointer || (!classRvalue && (argumentIsRvalue(i) || arg.Storage == nullptr)))
                            return false;
                        // A derived argument ties when both constructors bind the same base (rank 2).
                        const bool sameBase = i < dx.ranks.size() && i < dy.ranks.size()
                            && CxxSameBaseBindRank(dx.ranks[i], dy.ranks[i], x.params[k].TypeName);
                        if (arg.TypeAndValue.TypeName != x.params[k].TypeName && !sameBase) return false;
                    }
                    return true;
                };
                auto ctorSymbol = [](const Viable& v) {
                    FunctionSymbol sym;
                    sym.IsCxx = true;
                    sym.IsMethod = true;
                    sym.UniqueName = v.ctor->linkageName;
                    sym.Parameters = v.ctor->params;
                    return sym;
                };
                bool indistinguishable = distinct.size() > 1;
                for (size_t i = 0; indistinguishable && i < distinct.size(); ++i)
                {
                    indistinguishable = fullyRanked(*distinct[i]);
                    for (size_t j = i + 1; indistinguishable && j < distinct.size(); ++j)
                    {
                        bool crossing = false;
                        indistinguishable = CompareCxxConversionRanks(
                                distinct[i]->ranks, distinct[j]->ranks, crossing) == 0
                            && (!referenceMix(*distinct[i]->ctor, *distinct[j]->ctor)
                                || exactLvalueMixes(*distinct[i], *distinct[j])
                                || CxxLiteralArrayReferenceMix(*argVars, ctorSymbol(*distinct[i]),
                                                               ctorSymbol(*distinct[j]), 1));
                    }
                }
                if (indistinguishable)
                {
                    ambiguous = true;
                    for (const Viable* v : distinct) tied.push_back(v->ctor);
                }
            }
            if (!ambiguous) legacyPick(pool);
        }
        // A refused constructor stays in the raw record but is absent from the overload list: match it
        // when every argument spells its by-value parameter exactly (C++ still ranks it).
        auto refusedByValueCtor = [&]() -> const cflat_cinterop::RawCxxMember* {
            if (argVars != nullptr)
                if (auto record = cxxRecordEntries_.find(typeName);
                    record != cxxRecordEntries_.end())
                    for (const auto& member : Pin(record->second.members))
                    {
                        if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                            || !member.bindRefusal.starts_with("takes '")
                            || member.paramTypes.size() < argVars->size() + 1
                            || member.defaultArgs.size() != member.paramTypes.size())
                            continue;
                        bool defaultsAvailable = true;
                        for (size_t i = argVars->size() + 1; i < member.defaultArgs.size(); ++i)
                            defaultsAvailable = defaultsAvailable
                                && !member.defaultArgs[i].kind.empty()
                                && member.defaultArgs[i].kind != "unsupported";
                        if (!defaultsAvailable) continue;
                        const bool sameArguments = CxxArgumentsSpellMatch(
                            *argVars, member.paramTypes, 1);
                        if (sameArguments) return &member;
                    }
            return nullptr;
        };
        // clang ranks the refused by-value overload equal to a reference overload that binds the same
        // arguments (an lvalue vs const T&/T&, an xvalue vs T&&): the call is ambiguous.
        const cflat_cinterop::RawCxxMember* refusedTie = nullptr;
        if (!ambiguous && found != nullptr && argVars != nullptr
            && found->params.size() == argVars->size() + 1)
            if (const auto* refused = refusedByValueCtor(); refused != nullptr)
            {
                bool tie = true;
                bool anyReference = false;
                for (size_t k = 1; k < found->params.size() && tie; ++k)
                {
                    const size_t i = k - 1;
                    const TypeAndValue& param = found->params[k];
                    // A suffix-less literal has no TypeName: its C++ identity is the refused spelling.
                    const TypeAndValue& argument = (*argVars)[i].TypeAndValue;
                    if (!argument.TypeName.empty())
                    {
                        if (param.TypeName != argument.TypeName) { tie = false; break; }
                    }
                    else if (std::string selectedSpelling;
                             !CxxSpellingForCflatType(param.TypeName, selectedSpelling)
                             || SqueezeCxxSpelling(selectedSpelling)
                                != SqueezeCxxSpelling(refused->paramTypes[k]))
                    { tie = false; break; }
                    const bool isReference = param.IsAlias || param.IsRvalueRef;
                    if (!isReference) { tie = !param.Pointer; continue; }
                    anyReference = true;
                    if (param.IsRvalueRef)
                        tie = argumentIsRvalue(i);
                    else
                        tie = param.CxxConstRef() || !argumentIsRvalue(i);
                }
                if (tie && anyReference) refusedTie = refused;
            }
        if (refusedTie != nullptr && !ambiguous)
        {
            ambiguous = true;
            tied.assign(1, found);
        }
        if (ambiguous)
        {
            why = "matches more than one constructor overload";
            // Plan converting-constructors.md point 5: name every equal-rank candidate.
            std::string listed;
            std::set<std::string> spellings;
            for (const auto* candidate : tied)
            {
                std::string shape = DisplayCxxClassName(typeName) + "(";
                FunctionSymbol spelledCtor;
                spelledCtor.IsCxx = true;
                spelledCtor.UniqueName = candidate->linkageName;
                for (size_t i = 1; i < candidate->params.size(); ++i)
                {
                    if (i > 1) shape += ", ";
                    // A `T (&)[N]` or `T *const &` shows its C++ spelling: both map to a bare pointer.
                    if (CxxArrayReferenceSpelling(spelledCtor, i) || candidate->params[i].IsCxxRefToPointer)
                        if (std::string declared = CxxReferenceParameterSpelling(spelledCtor, i);
                            !declared.empty())
                        {
                            shape += declared;
                            continue;
                        }
                    if (candidate->params[i].Pointer
                        && candidate->params[i].ValuePointerDepth() >= 2
                        && !candidate->params[i].IsAlias && !candidate->params[i].IsRvalueRef)
                        if (const std::string declared = CxxReferenceParameterSpelling(spelledCtor, i);
                            !declared.empty() && declared.find_first_of("()[]&") == std::string::npos
                            && (CxxSpellingHasCvrQualifier(declared)
                                || CxxSpellingPointeeConstMask(
                                    declared, candidate->params[i].ValuePointerDepth()) != 0))
                        {
                            shape += declared;
                            continue;
                        }
                    shape += candidate->params[i].TypeName;
                    if (candidate->params[i].Pointer)
                        shape += candidate->params[i].IsAlias ? "&"
                            : std::string(std::max(candidate->params[i].ValuePointerDepth(), 1), '*');
                }
                shape += ")";
                if (spellings.insert(shape).second)
                    listed += (listed.empty() ? "" : ", ") + shape;
            }
            if (refusedTie != nullptr)
            {
                std::string shape = DisplayCxxClassName(typeName) + "(";
                for (size_t i = 1; i < refusedTie->paramTypes.size(); ++i)
                    shape += (i > 1 ? ", " : "") + refusedTie->paramTypes[i];
                listed += (listed.empty() ? "" : ", ") + shape + ")";
            }
            if (!listed.empty()) why += " (" + listed + ")";
            return nullptr;
        }
        if (found != nullptr) return found;
        if (rejectedIntegerFunctionPointer)
        {
            why = std::format("no overload of '{}' matches the given arguments.",
                              DisplayCxxClassName(typeName));
            return nullptr;
        }
        if (rejectedFunctionPointerToInteger)
        {
            why = std::format("no overload of '{}' matches the given arguments; "
                              "no matching conversion to parameter {} ('{}') of C++ constructor: "
                              "a function or pointer value cannot convert to an integer "
                              "(pointer -> integer needs an explicit cast)",
                              DisplayCxxClassName(typeName),
                              rejectedFunctionPointerIntegerParameter,
                              rejectedFunctionPointerIntegerType);
            return nullptr;
        }
        // A copy-deleted lvalue whose const T& constructor clang refused to instantiate.
        size_t sinkIndex = 0;
        std::string sinkParam, sinkCause;
        bool refusedRvalue = false;
        bool refusedCopySink = argVars != nullptr
            && FindRefusedCxxCopySink(typeName, "__ctor", *argVars, sinkIndex, sinkParam,
                                      sinkCause, refusedRvalue);
        // Constructor records include `this` at index zero. A defaulted allocator can make the
        // raw signature longer than this call, so match its provided prefix and verify the tail.
        if (!refusedCopySink && argVars != nullptr)
            if (auto record = cxxRecordEntries_.find(typeName);
                record != cxxRecordEntries_.end())
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                        || member.name != "__ctor"
                        || (!member.bindRefusal.starts_with("cannot be instantiated")
                            && !cxxConstructorBodyRefusals_.contains(member.linkageName))
                        || member.paramTypes.size() <= argVars->size() + 1
                        || member.defaultArgs.size() != member.paramTypes.size())
                        continue;
                    bool defaultsAvailable = true;
                    for (size_t i = argVars->size() + 1; i < member.defaultArgs.size(); ++i)
                        defaultsAvailable = defaultsAvailable
                            && !member.defaultArgs[i].kind.empty()
                            && member.defaultArgs[i].kind != "unsupported";
                    if (!defaultsAvailable) continue;
                    for (size_t i = 0; i < argVars->size(); ++i)
                    {
                        const auto& arg = (*argVars)[i];
                        if (!IsCopyDeletedCxxLvalue(arg)) continue;
                        std::string argSpelling;
                        if (!CxxSpellingForCflatType(arg.TypeAndValue.TypeName, argSpelling)
                            || member.paramTypes[i + 1] != "const " + argSpelling + " &"
                            || !CxxDiagnosticBlamesCopyOf(member.refusalCause, argSpelling))
                            continue;
                        sinkIndex = i;
                        sinkParam = i + 1 < member.paramNames.size()
                            ? member.paramNames[i + 1] : std::string();
                        if (sinkParam.empty())
                            sinkParam = std::format("parameter {}", i + 1);
                        sinkCause = member.refusalCause;
                        refusedCopySink = true;
                        break;
                    }
                    if (refusedCopySink) break;
                }
        if (refusedCopySink)
            {
                why = std::format("cannot copy C++ class '{}' into constructor parameter '{}': "
                                  "its copy constructor is deleted",
                                  DisplayCxxClassName((*argVars)[sinkIndex].TypeAndValue.TypeName),
                                  sinkParam);
                const std::string causeLine = CxxFirstDiagnosticLine(sinkCause);
                if (!causeLine.empty()) why += std::format(" (clang: {})", causeLine);
                return nullptr;
            }
        // A refused constructor stays in the raw record but is absent from the overload list: name its
        // incomplete by-value parameter when the arguments match it exactly (whatever else is viable by arity).
        auto incompleteCtorRefusal = [&]() -> std::string {
            if (const auto* member = refusedByValueCtor(); member != nullptr)
                return std::format("has an incomplete by-value constructor parameter: {}",
                                   member->bindRefusal);
            return {};
        };
        if (candidates == 0)
        {
            if (std::string refusal = incompleteCtorRefusal(); !refusal.empty())
            { why = std::move(refusal); return nullptr; }
            // REFDIAG: an aggregate takes its elements positionally; a scalar rvalue cannot bind a
            // non-const lvalue reference member (the refusal the brace and declaration forms give).
            if (argVars != nullptr && info->bases.empty()
                && cxxRecordEntries_.count(typeName) != 0
                && cxxRecordEntries_.at(typeName).fields.size() == argVars->size())
            {
                const auto& fields = cxxRecordEntries_.at(typeName).fields;
                for (size_t i = 0; i < argVars->size(); ++i)
                {
                    const NamedVariable& arg = (*argVars)[i];
                    const std::string& ctype = fields[i].ctype;
                    if (!arg.IsRvalue || arg.TypeAndValue.Pointer || IsCxxRecord(arg.TypeAndValue.TypeName)
                        || !ctype.ends_with(" &") || ctype.find("const") != std::string::npos)
                        continue;
                    why = std::format("member '{}' is a non-const lvalue reference and cannot bind an rvalue; "
                                      "pass an lvalue", fields[i].name);
                    return nullptr;
                }
            }
            why = std::format("has no constructor taking {} argument(s)", (uint64_t)argTypes.size());
            return nullptr;
        }
        if (!referenceRejection.empty())
        {
            why = referenceRejection;
            return nullptr;
        }
        if (!blockedWhy.empty())
        {
            if (info->hasCtorTemplate && argVars != nullptr
                && argVars->size() == argTypes.size())
            {
                std::string wrapperName;
                std::string wrapperError;
                auto* self = const_cast<LLVMBackend*>(this);
                const bool requested = self->RequestCxxVariadicConstructor(
                    typeName, *argVars, wrapperName, wrapperError);
                if (!requested && wrapperError.starts_with("clang: "))
                    why = wrapperError;
                else if (!requested && !self->lastCxxWrapperNoViableAtRequest_)
                {
                    std::string cause = self->CxxFirstDiagnosticLine(
                        self->lastCxxWrapperCause_);
                    if (size_t error = cause.find("error: "); error != std::string::npos)
                        cause.erase(0, error + 7);
                    why = cause.empty() ? blockedWhy : "clang: " + cause;
                }
                else
                    why = blockedWhy;
            }
            else
                why = blockedWhy;
            return nullptr;
        }
        if (std::string refusal = incompleteCtorRefusal(); !refusal.empty())
            why = std::move(refusal);
        else
            why = CxxCtorNoMatchReason(argTypes);
        return nullptr;
    }

/*
 * The call-argument builder blanks a primitive pointer's TypeName and keeps the declared pointee
 * in InferSourceTypeName. That name is the pointee only for a PROVEN single-level pointer: a
 * recorded depth of 1, or an unrecorded `&k` whose operand slot holds a non-pointer scalar.
 */
static bool IsProvenPrimitiveSinglePointerArg(const LLVMBackend::NamedVariable& arg)
{
        const auto& type = arg.TypeAndValue;
        if (!type.Pointer || !type.TypeName.empty() || arg.InferSourceTypeName == "void"
            || !LLVMBackend::IsPrimitiveTypeName(arg.InferSourceTypeName))
            return false;
        if (type.IsProvenSinglePointerDepth()) return true;
        if (type.PointerDepth != 0 || type.ElemPointer || !type.DepthIsAboutThisValue())
            return false;
        llvm::Type* slot = nullptr;
        if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(arg.Primary))
            slot = alloca->getAllocatedType();
        else if (auto* gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(arg.Primary))
            slot = gep->getResultElementType();
        else if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(arg.Primary))
            slot = global->getValueType();
        return slot != nullptr && (slot->isIntegerTy() || slot->isFloatingPointTy());
}

// A C++ null pointer constant (the literal 0, an imported zero macro), which converts to
// std::nullptr_t ([conv.ptr]) when no ctor takes it as an int. `isNullConstant` is
// IsNullPointerConstantArgument(arg, true), the one rule. Returns the argument as a nullptr value.
static bool ZeroLiteralAsNullptrArgument(const LLVMBackend::NamedVariable& arg, bool isNullConstant,
                                         llvm::LLVMContext& context, LLVMBackend::NamedVariable& out)
{
        if (!isNullConstant || arg.TypeAndValue.Pointer) return false;
        out = arg;
        out.Primary = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(context));
        out.BaseType = out.Primary->getType();
        out.Storage = nullptr;
        out.LiteralIdentity.clear();
        out.IsCxxMacroGlobal = false;
        out.IsCxxNullIntegerMacro = false;
        if (out.RarePtrs.engaged()) out.RarePtrs.mut().CxxFoldedConstGlobal = nullptr;
        out.TypeAndValue = {};
        out.TypeAndValue.IsCxxNullptrT = true;
        return true;
}

static LLVMBackend::TypeAndValue InferImplicitCxxArgumentType(
        const LLVMBackend::NamedVariable& arg, const LLVMBackend& backend)
{
        if (LLVMBackend::IsCxxFixedArrayArgument(arg))
            return LLVMBackend::CxxFixedArrayDecayType(arg);
        LLVMBackend::TypeAndValue type = arg.TypeAndValue;
        // A nullptr value converts through a ctor taking std::nullptr_t, never as a raw pointer.
        if (LLVMBackend::IsCxxNullTypedArgument(arg))
        {
            type.TypeName = "std.nullptr_t";
            type.Pointer = false;
            type.IsCxxNullptrT = true;
            return type;
        }
        // A pointer join can inherit its destination's class spelling; its arms are the source.
        if (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()
            && backend.JoinIsCharPointer(arg.Primary))
        {
            type.TypeName = "char";
            type.Pointer = true;
            type.ElemPointer = false;
            type.IsArrayView = false;
            type.IsFunctionPointer = false;
            type.CxxRefLevel = -1;
            type.IsAlias = false;
            type.IsRvalueRef = false;
            type.IsCxxRefToPointer = false;
            return type;
        }
        // A blanked primitive pointer: a C++ ctor needs `int*` back, as the spelled `T(&k)` does.
        if (IsProvenPrimitiveSinglePointerArg(arg))
            type.TypeName = arg.InferSourceTypeName;
        if (type.TypeName.empty() && type.Pointer)
        {
            if (!arg.InferSourceTypeName.empty())
                type.TypeName = arg.InferSourceTypeName;
            return type;
        }
        if (!type.TypeName.empty() || type.Pointer || arg.BaseType == nullptr)
            return type;
        if (!arg.InferSourceTypeName.empty())
        {
            type.TypeName = arg.InferSourceTypeName;
            return type;
        }
        if (arg.BaseType->isFloatingPointTy())
        {
            type.TypeName = arg.BaseType->isFloatTy() ? "float" : "double";
            return type;
        }
        if (arg.BaseType->isIntegerTy())
        {
            if (llvm::isa<llvm::ConstantInt>(arg.Primary))
            {
                // A bool literal is an i1 constant; it is a C++ bool, so B(bool) outranks B(int).
                if (arg.BaseType->getIntegerBitWidth() == 1) type.TypeName = "bool";
                else type.TypeName = arg.BaseType->getIntegerBitWidth() > 32 ? "i64" : "int";
                return type;
            }
            switch (arg.BaseType->getIntegerBitWidth())
            {
                case 1:  type.TypeName = "bool";  break;
                case 8:  type.TypeName = "char";  break;
                case 16: type.TypeName = "short"; break;
                case 32: type.TypeName = "int";   break;
                case 64: type.TypeName = "i64";   break;
                default: break;
            }
            return type;
        }
        if (arg.BaseType->isPointerTy())
            if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                constant != nullptr && backend.IsStringLiteralConstant(constant))
            {
                type.TypeName = "char";
                type.Pointer = true;
            }
        // A C++ operator result (Eigen's `a + b`) can arrive with only its record struct type.
        if (auto* record = llvm::dyn_cast<llvm::StructType>(arg.BaseType);
            record != nullptr && record->hasName() && backend.IsCxxRecord(record->getName().str()))
            type.TypeName = record->getName().str();
        return type;
}

std::string LLVMBackend::ExplicitCxxConstructorBlocking(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes)
{
        TryBindRefusedCxxMember(typeName, "__ctor", argTypes.size());
        std::string why;
        if (SelectCxxConstructor(typeName, argTypes, why, /*allowNumericConversions*/ true,
                                 nullptr, /*allowExplicit*/ false) != nullptr)
            return {};
        why.clear();
        const auto* any = SelectCxxConstructor(typeName, argTypes, why,
                                               /*allowNumericConversions*/ true, nullptr,
                                               /*allowExplicit*/ true);
        if (any == nullptr || !any->isExplicit) return {};
        std::string shape = typeName + "(";
        for (size_t i = 1; i < any->params.size(); ++i)
        {
            if (i > 1) shape += ", ";
            shape += any->params[i].TypeName;
            if (any->params[i].Pointer) shape += any->params[i].IsAlias ? "&" : "*";
        }
        return shape + ")";
}

/*
 * One classification for the ONE implicit user-defined conversion C++ allows at an argument, so
 * the ranking predicate and the failure note can never disagree about why a cell was refused.
 */
LLVMBackend::CxxArgConversion LLVMBackend::ClassifyCxxImplicitArgument(
        const NamedVariable& arg, const TypeAndValue& param, bool cxxByValueParam,
        bool allowTemplateClassConversion, bool allowScalarNarrowing)
{
        // An unnamed `new T[n]` result is a thin view that C++ receives as the T* it decays to,
        // as the spelled `T(new T[n])` does; a named `int[]` binding keeps its CFlat rule.
        if (arg.TypeAndValue.IsArrayView && arg.TypeAndValue.Pointer && arg.Storage == nullptr
            && IsRawArrayResult(arg.Primary))
        {
            NamedVariable decayed = arg;
            decayed.TypeAndValue.IsArrayView = false;
            // A call argument blanks a primitive pointee's TypeName; restore it as C++ spells it.
            if (decayed.TypeAndValue.TypeName.empty())
                decayed.TypeAndValue.TypeName = decayed.InferSourceTypeName;
            return ClassifyCxxImplicitArgument(decayed, param, cxxByValueParam,
                                               allowTemplateClassConversion, allowScalarNarrowing);
        }
        // R5: a raw T* (or nullptr) at a std::unique_ptr<T> parameter - the `unique T*` sugar -
        // adopts through unique_ptr(pointer); a non-const lvalue reference still takes no temp.
        if (!param.IsInterface && IsRawPointerForCxxUniquePtr(param.TypeName, arg))
            return param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef()
                    && !param.ElemPointer && !cxxByValueParam
                ? CxxArgConversion::NonConstLvalueRef : CxxArgConversion::Convertible;
        // Every remaining answer other than NotApplicable needs a C++ class with constructors
        // (IsForeignCxxClassWithConstructors), and none can exist while no C++ record is known.
        if (cxxNontrivialRecords_.empty() && cxxRecords_.empty() && cxxRecordEntries_.empty()
            && pendingCxxRecordProjections_.empty() && pendingCxxMemberProjections_.empty())
            return CxxArgConversion::NotApplicable;
        // A CFlat closure handed to C++ constructs the class from its owning __cflat_closure<>;
        // clang decides at the generated constructor wrapper (std::function's template ctor).
        if (!arg.RareFields.get().CxxClosureSignature.empty())
        {
            if (param.TypeName.empty() || param.Pointer || param.IsInterface
                || !IsForeignCxxClassWithConstructors(param.TypeName))
                return CxxArgConversion::NotApplicable;
            return param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef()
                    && !param.ElemPointer && !cxxByValueParam
                ? CxxArgConversion::NonConstLvalueRef : CxxArgConversion::Convertible;
        }
        TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        // A class pointer needs an explicit opt-in; raw void* and resolved char* remain data pointers.
        const bool classPointerArg = argType.Pointer
            && !IsCxxNullTypedArgument(arg)
            && ((argType.TypeName.empty() && arg.InferSourceTypeName != "void"
                 && !IsProvenPrimitiveSinglePointerArg(arg))
                || IsCxxRecord(argType.TypeName)
                || dataStructures.count(argType.TypeName) != 0
                || argType.IsFunctionPointer || argType.IsArrayView);
        if (param.TypeName.empty() || param.IsInterface
            || (classPointerArg && (!arg.AllowCxxClassPointerCtorConversion
                || (param.Pointer && (!param.IsAlias || param.IsCxxRefToPointer))))
            || (param.Pointer && !cxxByValueParam
                && (!param.IsAlias || param.IsCxxRefToPointer)
                && !IsForeignCxxClassWithConstructors(param.TypeName))
            || !IsForeignCxxClassWithConstructors(param.TypeName)
            || argType.TypeName == param.TypeName)
            return CxxArgConversion::NotApplicable;

        argType.IsScopedEnum = argType.IsScopedEnum || IsScopedEnumTypeName(argType.TypeName);
        if (argType.TypeName.empty()) return CxxArgConversion::NotApplicable;
        if (param.IsAlias && !param.IsRvalueRef && param.CxxConstRef()
            && param.IsCxxPointeeVolatile && !argType.Pointer
            && IsCxxRecord(argType.TypeName) && IsCxxRecord(param.TypeName)
            && !IsCxxBaseOf(param.TypeName, argType.TypeName))
        {
            // A volatile lvalue reference cannot bind a converting-constructor temporary.
            // Keep only a source conversion operator whose result binds to this reference.
            return CxxConversionOperatorTo(argType.TypeName, param, false,
                nullptr, nullptr, nullptr, &arg).empty()
                ? CxxArgConversion::NotApplicable : CxxArgConversion::Convertible;
        }
        const size_t sourceTemplate = argType.TypeName.find('$');
        const size_t targetTemplate = param.TypeName.find('$');
        const bool bothTemplateSpecializations = sourceTemplate != std::string::npos
            && targetTemplate != std::string::npos;
        const bool plainClassPair = sourceTemplate == std::string::npos
            && targetTemplate == std::string::npos;
        // Constructor templates are absent from the extracted list, so ask clang to prove this
        // class-to-class user-defined sequence before ranking a C++ value/rvalue parameter.
        // A lone candidate's `const X&` / `X&&` binds the converted temporary too ([dcl.init.ref]).
        if ((allowTemplateClassConversion || param.IsRvalueRef || param.CxxConstRef())
            && IsCxxRecord(argType.TypeName)
            && (cxxByValueParam || param.IsRvalueRef || param.CxxConstRef()))
        {
            const CxxClassInfo* target = GetCxxClassInfoWithConstructors(param.TypeName);
            if (target != nullptr && target->hasCtorTemplate
                && (bothTemplateSpecializations || plainClassPair))
            {
                NamedVariable probe = arg;
                probe.TypeAndValue = argType;
                std::string wrapperName;
                std::string wrapperError;
                if (RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName,
                                                  wrapperError, /*copyInit*/ true))
                    return CxxArgConversion::Convertible;
            }
        }
        // A class argument into a class reachable only through constructor templates keeps the
        // C++-side call path it had before those templates were recorded.
        if (IsCxxRecord(argType.TypeName)
            && !IsForeignCxxClassWithConstructors(param.TypeName, /*countCtorTemplates*/ false))
            return CxxArgConversion::NotApplicable;
        std::string argSpelling;
        std::string paramSpelling;
        if (CxxSpellingForCflatType(argType.TypeName, argSpelling)
            && CxxSpellingForCflatType(param.TypeName, paramSpelling)
            && SqueezeCxxSpelling(argSpelling) == SqueezeCxxSpelling(paramSpelling))
            return CxxArgConversion::NotApplicable;
        // A non-const lvalue reference never takes a user-defined conversion - the temporary has
        // no address. A member's reference arrives bare with IsAlias, so key on IsAlias alone.
        const bool nonConstLvalueRef = param.IsAlias && !param.IsRvalueRef
            && !param.CxxConstRef() && !param.ElemPointer && !cxxByValueParam;
        auto answer = [&](CxxArgConversion found) {
            return nonConstLvalueRef ? CxxArgConversion::NonConstLvalueRef : found;
        };
        // An unnamed imported enum is represented as int, so the listed int ctor would
        // otherwise return before clang can rank the enum template's exact match.
        if (!nonConstLvalueRef && CxxUnnamedEnumTemplateArgument(param.TypeName, arg))
            {
                NamedVariable probe = arg;
                probe.TypeAndValue = argType;
                std::string wrapperName;
                std::string wrapperError;
                if (RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName,
                                                  wrapperError, /*copyInit*/ true))
                    return answer(CxxArgConversion::Convertible);
            }
        if (IsCxxSharedPtrUpcast(argType, param)) return answer(CxxArgConversion::Convertible);
        // A derived lvalue binds directly to a C++ base reference. Do not turn that standard
        // conversion into a user-defined base copy, even when the base has a copy constructor.
        if (param.IsAlias && !param.ElemPointer && IsCxxDerivedToBaseValue(argType, param, nullptr))
            return CxxArgConversion::NotApplicable;
        // A derived-class value slices to a PUBLIC base parameter through the base's copy ctor,
        // unless a base ctor taking the derived type (`B(const D&)`) outranks it.
        NamedVariable slicedArg = arg;
        bool slicedNonVirtual = false;
        if (IsCxxDerivedToBaseValue(argType, param, nullptr)
            && !SelectsCxxNonCopyCtorForDerived(param.TypeName, arg, argType, allowScalarNarrowing))
        {
            const auto routes = CollectCxxBaseRoutes(argType.TypeName, param.TypeName, false);
            slicedNonVirtual = !routes.unknown && !routes.viaVirtual && routes.nonVirtual == 1;
            argType.TypeName = param.TypeName;
            // A moved derived value with no base move ctor copies its base (`const B&` binds it).
            if (argType.IsMove && !CxxSliceKeepsMove(param.TypeName)) argType.IsMove = false;
            slicedArg.TypeAndValue = argType;
            slicedArg.TypeAndValue.VariableName = arg.TypeAndValue.VariableName;
        }
        std::string why;
        // A scalar-reference overload set is clang's to rank: the copy-initializing probe
        // answers, never the listed pick.
        if (CxxCtorForwardsScalarReference(param.TypeName, { argType }))
        {
            if (nonConstLvalueRef) return CxxArgConversion::NotApplicable;
            NamedVariable probe = arg;
            probe.TypeAndValue = argType;
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName,
                                              wrapperError, /*copyInit*/ true))
                return answer(CxxArgConversion::Convertible);
            // Clang's pick has a body that failed to instantiate: the use site refuses it.
            return wrapperError.starts_with("clang: ") ? answer(CxxArgConversion::Convertible)
                                                       : CxxArgConversion::NotApplicable;
        }
        // The argument's provenance lets a moved class source prove it binds `T(U&&)`.
        const std::vector<NamedVariable> argVars = { slicedArg };
        TryBindRefusedCxxMember(param.TypeName, "__ctor", 1);
        const CxxClassInfo::Structor* selectedCtor = SelectCxxConstructor(
            param.TypeName, { argType }, why, /*allowNumericConversions*/ true, &argVars,
            /*allowExplicit*/ false, allowScalarNarrowing);
        if (selectedCtor != nullptr)
        {
            if (classPointerArg && arg.AllowCxxClassPointerCtorConversion)
            {
                const TypeAndValue* ctorArg = selectedCtor->params.size() > 1
                    ? &selectedCtor->params[1] : nullptr;
                const bool pointerByValue = ctorArg != nullptr && ctorArg->Pointer
                    && !ctorArg->ElemPointer && !ctorArg->IsAlias
                    && !ctorArg->IsCxxRefToPointer && !ctorArg->IsRvalueRef;
                const bool constPointerRef = ctorArg != nullptr && ctorArg->Pointer
                    && !ctorArg->ElemPointer && ctorArg->IsAlias
                    && ctorArg->IsCxxRefToPointer && ctorArg->CxxConstRef()
                    && !ctorArg->IsRvalueRef;
                // Depth 2: the same class at every level, const added only as [conv.qual] allows.
                const bool deepQualified = ctorArg != nullptr && ctorArg->Pointer
                    && argType.ValuePointerDepth() == 2 && ctorArg->ValuePointerDepth() == 2
                    && !ctorArg->IsAlias && !ctorArg->IsCxxRefToPointer && !ctorArg->IsRvalueRef
                    && ResolveTypeAlias(ctorArg->TypeName) == ResolveTypeAlias(argType.TypeName)
                    && IsCxxDeepQualificationConversion(argType, argType.PointeeConstMask(),
                                                        *ctorArg, {});
                // Depth 2 into `(const) void*` is the [conv.ptr] object-pointer conversion.
                const bool deepToVoid = pointerByValue && argType.ValuePointerDepth() == 2
                    && ctorArg->ValuePointerDepth() == 1 && ResolveTypeAlias(ctorArg->TypeName) == "void";
                if ((!pointerByValue && !constPointerRef && !deepQualified)
                    || (argType.ValuePointerDepth() == 2 && !deepQualified && !deepToVoid))
                    return CxxArgConversion::NotApplicable;
            }
            return answer(CxxArgConversion::Convertible);
        }
        if (classPointerArg && arg.AllowCxxClassPointerBoolCtorConversion
            && CxxClassPointerBoolCtor(param.TypeName, why) != nullptr)
            return answer(CxxArgConversion::Convertible);
        // The literal 0 with no int-taking ctor: a null pointer constant into a nullptr_t ctor.
        // Copy-initialization skips explicit constructors, so this route is tried before the block.
        if (NamedVariable nullArg; ZeroLiteralAsNullptrArgument(arg,
                IsNullPointerConstantArgument(arg, true), *context, nullArg)
            && ClassifyCxxImplicitArgument(nullArg, param, cxxByValueParam,
                                           allowTemplateClassConversion)
                == CxxArgConversion::Convertible)
            return answer(CxxArgConversion::Convertible);
        if (!ExplicitCxxConstructorBlocking(param.TypeName, { argType }).empty())
            return answer(CxxArgConversion::ExplicitCtor);
        // A class source whose only route is its `operator X()` into a by-value / reference param:
        // clang copy-initializes the result (an ambiguous or explicit route refuses there).
        const bool byValueClassParam = cxxByValueParam && !param.Pointer && !param.IsCxxRef();
        if ((byValueClassParam || param.IsRvalueRef || param.CxxConstRef()) && !argType.Pointer
            && IsCxxRecord(argType.TypeName) && HasImplicitClassConversionOperator(argType.TypeName, false,
                                                                           cxxOperatorClassRefConversion))
        {
            NamedVariable probe = arg;
            probe.TypeAndValue = argType;
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName, wrapperError,
                                              /*copyInit*/ true))
                return CxxArgConversion::Convertible;
        }
        // Past this point only a speculative clang request could answer, and it re-registers the
        // class - never run it for a parameter that could not have taken the conversion anyway.
        if (nonConstLvalueRef) return CxxArgConversion::NotApplicable;
        // Enum -> class goes through a trait-gated SFINAE ctor template the imported inventory
        // may not retain, so clang decides this narrow, lazy case.
        const bool enumArgument = argType.IsScopedEnum || !argType.Rare.get().EnumBacking.empty()
            || enumBackingTypes.count(argType.TypeName) != 0
            || !ResolveEnumTypeName(argType.TypeName).empty()
            || CxxUnnamedEnumExpression(arg.Storage) != nullptr
            || (!argType.TypeName.empty() && arg.BaseType != nullptr
                && arg.BaseType->isIntegerTy()
                && !IsPrimitiveTypeName(argType.TypeName)
                && !IsCxxRecord(argType.TypeName)
                && dataStructures.count(argType.TypeName) == 0);
        const CxxClassInfo* enumTargetInfo = GetCxxClassInfoWithConstructors(param.TypeName);
        if (enumArgument && enumTargetInfo != nullptr && enumTargetInfo->hasCtorTemplate)
        {
            NamedVariable probe = arg;
            probe.TypeAndValue = argType;
            std::string wrapperName;
            std::string wrapperError;
            const bool accepted = RequestCxxVariadicConstructor(param.TypeName, { probe },
                wrapperName, wrapperError, /*copyInit*/ true);
            return accepted ? answer(CxxArgConversion::Convertible)
                            : CxxArgConversion::NotApplicable;
        }
        // A converting constructor clang never lists as a member (std::optional's
        // `template <class U> optional(U&&)`): ask C++ itself whether the conversion compiles.
        // Only for a class with NO listed constructor, or a constructor TEMPLATE fed a non-class
        // argument (a class argument keeps the C++-side call path) - a speculative clang request
        // re-registers the class. The probe copy-initializes: an explicit ctor never converts.
        const auto* info = GetCxxClassInfoWithConstructors(param.TypeName);
        const bool plainClassReferenceCtor
            = (param.IsRvalueRef || param.CxxConstRef())
                && argType.TypeName.find('$') == std::string::npos
                && param.TypeName.find('$') == std::string::npos;
        // A slice into a base whose only listed ctors take no argument (a bound `= default`
        // init) still asks clang: the implicit copy / move is never listed.
        const bool slicedWithoutUnaryCtor = info != nullptr && slicedNonVirtual
            && std::none_of(info->constructors.begin(), info->constructors.end(),
                            [](const CxxClassInfo::Structor& c) { return c.params.size() >= 2; });
        if (info == nullptr || (!info->constructors.empty() && !slicedWithoutUnaryCtor
                                && !(info->hasCtorTemplate
                                     && (!IsCxxRecord(argType.TypeName)
                                         || plainClassReferenceCtor))))
            return CxxArgConversion::NotApplicable;
        NamedVariable probe = arg;
        probe.TypeAndValue = argType;
        std::string wrapperName;
        std::string wrapperError;
        return RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName, wrapperError,
                                             /*copyInit*/ true)
            ? CxxArgConversion::Convertible : CxxArgConversion::NotApplicable;
}

bool LLVMBackend::CanImplicitlyConstructCxxClass(const NamedVariable& arg,
                                                  const TypeAndValue& param,
                                                  bool cxxByValueParam,
                                                  bool allowTemplateClassConversion)
{
        return ClassifyCxxImplicitArgument(arg, param, cxxByValueParam,
                                           allowTemplateClassConversion)
            == CxxArgConversion::Convertible;
}

/*
 * The extracted ctor list omits templates, and a CFlat callee has no C++ call wrapper to convert
 * in, so ask clang the copy-initialization question once per (source, target) shape. A C++
 * callee never asks here: its whole-call wrapper decides (a private-dtor result refuses there).
 */
bool LLVMBackend::CflatClassParamCopyInitsByCtorTemplate(const NamedVariable& arg,
                                                         const TypeAndValue& param,
                                                         bool* viaSourceOperator)
{
        if (param.Pointer || param.ElemPointer || param.IsAlias || param.IsRvalueRef
            || param.IsInterface || param.TypeName.empty() || !IsCxxRecord(param.TypeName))
            return false;
        TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        if (argType.Pointer || argType.ElemPointer || argType.TypeName.empty()
            || !IsCxxRecord(argType.TypeName)
            || ResolveTypeAlias(argType.TypeName) == ResolveTypeAlias(param.TypeName))
            return false;
        const CxxClassInfo* info = GetCxxClassInfo(param.TypeName);
        // The source's own `operator T()` / `operator T&()` copy-initializes too ([over.match.copy]);
        // a derived source never reaches it (the base copy ctor slices, [dcl.init]).
        if (info == nullptr) return false;
        if (!info->hasCtorTemplate
            && (IsCxxBaseOf(param.TypeName, argType.TypeName)
                || !HasImplicitClassConversionOperator(argType.TypeName,
                                                       /*includePointerTargets*/ false,
                                                       /*includeClassReferenceTargets*/ true)))
            return false;
        llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = param.TypeName });
        if (objectType == nullptr || !objectType->isSized()) return false;
        NamedVariable probe = arg;
        probe.TypeAndValue = argType;
        probe.TypeAndValue.VariableName.clear();
        const std::string key = argType.TypeName + "|" + param.TypeName + "|"
            + std::to_string(argType.ConstMask) + (argType.IsConstObject() ? "c" : "")
            + (arg.IsRvalue ? "r" : "l");
        if (auto it = cflatParamCtorTemplateVerdicts_.find(key);
            it != cflatParamCtorTemplateVerdicts_.end())
        {
            if (it->second && viaSourceOperator != nullptr) *viaSourceOperator = !info->hasCtorTemplate;
            return it->second;
        }
        std::string wrapperName;
        std::string wrapperError;
        const bool accepted = RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName,
                                                            wrapperError, /*copyInit*/ true);
        cflatParamCtorTemplateVerdicts_.emplace(key, accepted);
        if (accepted && viaSourceOperator != nullptr) *viaSourceOperator = !info->hasCtorTemplate;
        return accepted;
}

bool LLVMBackend::IsCxxConvertingTemporaryForRvalueRef(const NamedVariable& arg,
                                                       const TypeAndValue& param,
                                                       bool allowTemplateClassConversion)
{
        if (!param.IsRvalueRef || !param.Pointer || param.ElemPointer || param.IsCxxRefToPointer
            || param.TypeName.empty())
            return false;
        const TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        TypeAndValue scalarReferent = param;
        scalarReferent.Pointer = scalarReferent.IsAlias = scalarReferent.IsRvalueRef = false;
        scalarReferent.PointerDepth = 0;
        if (!argType.Pointer && scalarReferent.IsPrimitive()
            && (IsProvenCxxScalarLvalue(arg) || (IsCxxIntStoredNarrow(arg, arg.BaseType)
                && CanonicalPrimitiveTypeName(ResolveTypeAlias(param.TypeName)) != "int")))
        {
            if (argType.IsPrimitive()
                && ClassifyScalarArgConversion(arg, scalarReferent) == ScalarArgConversion::Widen)
                return true; // standard conversion creates the rvalue; it does not move the source
            const std::string enumType = ResolveEnumTypeName(argType.TypeName.empty()
            ? arg.InferSourceTypeName.get() : argType.TypeName);
            if (scalarReferent.IsInteger() != -1 && !enumType.empty() && !IsScopedEnumTypeName(enumType)
                && enumPromotedTypes_.count(enumType) != 0
                && ResolveEnumTypeName(scalarReferent.TypeName).empty())
                return true; // an unscoped enum conversion materializes the scalar referent
        }
        if (!IsCxxRecord(param.TypeName)) return false;
        // A reference-related lvalue (same class or a derived one) binds directly or not at all.
        if (!argType.Pointer && !argType.TypeName.empty()
            && (argType.TypeName == param.TypeName
                || (IsCxxRecord(argType.TypeName) && IsCxxBaseOf(param.TypeName, argType.TypeName))))
            return false;
        // Cheap filter: some listed converting ctor or conversion operator could make the temp.
        const bool viaCtor = CanImplicitlyConstructCxxClass(arg, param, /*cxxByValueParam*/ false,
                                                            allowTemplateClassConversion);
        const bool constClassSource = !argType.Pointer && IsCxxRecord(argType.TypeName)
            && CxxConstReceiverKind(arg) != 0;
        TypeAndValue referent = param;
        referent.Pointer = referent.IsAlias = referent.IsRvalueRef = false;
        referent.PointerDepth = 0;
        // `operator X&&()` binds its xvalue result directly; clang's probe below still decides.
        if (!viaCtor && !constClassSource && (argType.Pointer || argType.TypeName.empty()
                         || (CxxConversionOperatorTo(argType.TypeName, referent, false).empty()
                             && CxxConversionOperatorTo(argType.TypeName, param, false).empty())))
            return false;
        // Clang decides: `X&& r = source;` on the source's real cv and category (ambiguity between
        // a ctor and an operator, a const source into a `T(S&)` ctor, explicit, constraints).
        std::string parameter;
        std::string targetSpelling;
        const std::string key = CxxRvalueRefBindKey(arg, param, parameter, targetSpelling);
        if (key.empty()) return false;
        if (auto known = cxxRvalueRefBindVerdicts_.find(key); known != cxxRvalueRefBindVerdicts_.end())
            return known->second.first;
        bool verdict = false;
        std::string error;
        auto groupIt = cxxTypeOwnerGroup_.find(param.TypeName);
        if (groupIt != cxxTypeOwnerGroup_.end())
        {
            std::string generatedTypeSource;
            std::set<size_t> dependencySet;
            std::unordered_set<std::string> incompleteTypes;
            GeneratedCxxDefinitionsFor({ param.TypeName, argType.TypeName }, generatedTypeSource,
                                       dependencySet, incompleteTypes);
            std::vector<size_t> dependencies(dependencySet.begin(), dependencySet.end());
            std::unordered_set<std::string> visitedTypes;
            CollectCxxTypeOwnerGroups(param.TypeName, dependencies, visitedTypes);
            CollectCxxTypeOwnerGroups(argType.TypeName, dependencies, visitedTypes);
            CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencies);
            if (!group.headers.empty())
            {
                const std::string wrapperName = std::format("__cflat_rrbind_{:016x}",
                    HashWrapperKey("rrbind|" + key));
                const std::string wrapperSource = "extern \"C\" __attribute__((weak)) void "
                    + wrapperName + "(" + parameter + " p0) { " + targetSpelling
                    + " && r = p0; (void)r; }\n";
                CxxRequestGroupScope groupScope(*this, &group);
                CSigEntry bound;
                verdict = RequestGeneratedCxxWrapper(group, generatedTypeSource + wrapperSource,
                                                     wrapperName, "RVALUE_REF_BIND", bound, error,
                                                     incompleteTypes.empty());
                if (verbose)
                    std::cout << std::format("[verbose]   rvalue-ref bind probe {} -> {}\n", key,
                                             verdict ? "binds" : "refused");
            }
        }
        cxxRvalueRefBindVerdicts_.emplace(key, std::pair{ verdict, verdict ? std::string()
                                                                  : FirstCxxErrorLine(error) });
        return verdict;
}

// "<source parameter spelling>|<target spelling>", or empty when either has no C++ spelling.
std::string LLVMBackend::CxxRvalueRefBindKey(const NamedVariable& arg, const TypeAndValue& param,
                                             std::string& parameter, std::string& targetSpelling)
{
        const TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        std::string sourceSpelling;
        if (!CxxSpellingForCflatType(argType.TypeName, sourceSpelling)
            || !CxxSpellingForCflatType(param.TypeName, targetSpelling))
            return {};
        if (argType.Pointer)
            parameter = (argType.PointeeConstBit() ? "const " : "") + sourceSpelling
                + " " + std::string(std::max(argType.ValuePointerDepth(), 1), '*');
        else
            parameter = (CxxConstReceiverKind(arg) != 0 ? "const " : "") + sourceSpelling + " &";
        return parameter + "|" + targetSpelling;
}

// Clang's refusal of `T r = source;` on the source's real cv and category (an rvalue source is
// spelled as an xvalue), empty when it compiles. Asked only on a refused path; cached per shape.
std::string LLVMBackend::CxxCopyInitRefusal(const NamedVariable& arg, const std::string& targetType)
{
        TypeAndValue target;
        target.TypeName = targetType;
        std::string parameter;
        std::string targetSpelling;
        std::string key = CxxRvalueRefBindKey(arg, target, parameter, targetSpelling);
        const TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        if (key.empty() || argType.Pointer || !parameter.ends_with(" &")) return {};
        const bool rvalue = IsCxxRvalueReferenceArgument(arg);
        key = (rvalue ? "copyinit|rvalue|" : "copyinit|lvalue|") + key;
        if (auto known = cxxRvalueRefBindVerdicts_.find(key); known != cxxRvalueRefBindVerdicts_.end())
            return known->second.first ? std::string() : known->second.second;
        bool verdict = true;
        std::string error;
        auto groupIt = cxxTypeOwnerGroup_.find(targetType);
        if (groupIt == cxxTypeOwnerGroup_.end()) return {};
        std::string generatedTypeSource;
        std::set<size_t> dependencySet;
        std::unordered_set<std::string> incompleteTypes;
        GeneratedCxxDefinitionsFor({ targetType, argType.TypeName }, generatedTypeSource,
                                   dependencySet, incompleteTypes);
        std::vector<size_t> dependencies(dependencySet.begin(), dependencySet.end());
        std::unordered_set<std::string> visitedTypes;
        CollectCxxTypeOwnerGroups(targetType, dependencies, visitedTypes);
        CollectCxxTypeOwnerGroups(argType.TypeName, dependencies, visitedTypes);
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencies);
        if (group.headers.empty()) return {};
        const std::string wrapperName = std::format("__cflat_copyinit_{:016x}",
            HashWrapperKey(key));
        const std::string initializer = rvalue
            ? "static_cast<" + parameter.substr(0, parameter.size() - 1) + "&&>(p0)" : "p0";
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) void "
            + wrapperName + "(" + parameter + " p0) { " + targetSpelling + " r = "
            + initializer + "; (void)r; }\n";
        {
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry bound;
            verdict = RequestGeneratedCxxWrapper(group, generatedTypeSource + wrapperSource,
                                                 wrapperName, "COPY_INIT", bound, error,
                                                 incompleteTypes.empty());
        }
        if (verbose)
            std::cout << std::format("[verbose]   copy-init probe {} -> {}\n", key,
                                     verdict ? "compiles" : "refused");
        const std::string line = verdict ? std::string() : FirstCxxErrorLine(error);
        cxxRvalueRefBindVerdicts_.emplace(key, std::pair{ verdict, line });
        return line;
}

std::string LLVMBackend::CxxRvalueRefBindRefusal(const NamedVariable& arg, const TypeAndValue& param)
{
        std::string parameter;
        std::string targetSpelling;
        const std::string key = CxxRvalueRefBindKey(arg, param, parameter, targetSpelling);
        auto known = cxxRvalueRefBindVerdicts_.find(key);
        if (key.empty() || known == cxxRvalueRefBindVerdicts_.end() || known->second.first
            || known->second.second.empty())
            return {};
        std::string source = parameter.substr(0, parameter.size() - 2);
        return std::format("no implicit conversion from '{}' binds '{} &&' (clang: {})",
                           parameter.ends_with(" &") ? source : parameter, targetSpelling,
                           known->second.second);
}

// A class source whose only reference conversion to the parameter's class sits in a private /
// protected base: clang refuses the binding as an access error. Its text, or empty.
std::string LLVMBackend::CxxInaccessibleReferenceConversionRefusal(const NamedVariable& arg,
                                                                   const TypeAndValue& param)
{
        if ((!param.IsAlias && !(param.IsRvalueRef && param.Pointer)) || param.ElemPointer
            || param.IsCxxRefToPointer || !IsCxxRecord(param.TypeName))
            return {};
        const TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        if (argType.Pointer || !IsCxxRecord(argType.TypeName) || argType.TypeName == param.TypeName
            || IsCxxBaseOf(param.TypeName, argType.TypeName))
            return {};
        std::set<std::string> visited;
        auto hidden = [&](auto&& self, const std::string& recordName, bool inaccessible) -> bool {
            if (!visited.insert(recordName).second) return false;
            EnsureCxxRecordProjected(recordName, false);
            auto record = cxxRecordEntries_.find(recordName);
            if (record == cxxRecordEntries_.end()) return false;
            if (inaccessible)
                for (const auto& member : Pin(record->second.members))
                {
                    TypeAndValue ret;
                    if (member.isConversion && !member.isExplicit && !member.isDeleted
                        && member.retType.find('&') != std::string::npos
                        && MapCTypeToTypeAndValue(member.retType, ret, true)
                        && (ret.TypeName == param.TypeName || IsCxxBaseOf(param.TypeName, ret.TypeName)))
                        return true;
                }
            const std::vector<cflat_cinterop::RawCxxBase> bases = record->second.bases;
            for (const auto& base : bases)
            {
                const std::string baseName = ResolveCxxBaseRecordName(base);
                if (!baseName.empty()
                    && self(self, baseName, inaccessible || base.access != cflat_cinterop::AccessPublic))
                    return true;
            }
            return false;
        };
        if (!hidden(hidden, argType.TypeName, false)) return {};
        std::string parameter;
        std::string targetSpelling;
        std::string key = CxxRvalueRefBindKey(arg, param, parameter, targetSpelling);
        if (key.empty()) return {};
        const std::string reference = param.IsRvalueRef ? targetSpelling + " &&"
            : (param.CxxConstRef() ? "const " : "") + targetSpelling + " &";
        key = "refbind|" + reference + "|" + key;
        if (auto known = cxxRvalueRefBindVerdicts_.find(key); known != cxxRvalueRefBindVerdicts_.end())
            return known->second.second;
        auto groupIt = cxxTypeOwnerGroup_.find(param.TypeName);
        if (groupIt == cxxTypeOwnerGroup_.end()) return {};
        std::string generatedTypeSource;
        std::set<size_t> dependencySet;
        std::unordered_set<std::string> incompleteTypes;
        GeneratedCxxDefinitionsFor({ param.TypeName, argType.TypeName }, generatedTypeSource,
                                   dependencySet, incompleteTypes);
        std::vector<size_t> dependencies(dependencySet.begin(), dependencySet.end());
        std::unordered_set<std::string> visitedTypes;
        CollectCxxTypeOwnerGroups(param.TypeName, dependencies, visitedTypes);
        CollectCxxTypeOwnerGroups(argType.TypeName, dependencies, visitedTypes);
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencies);
        if (group.headers.empty()) return {};
        const std::string wrapperName = std::format("__cflat_refbind_{:016x}", HashWrapperKey(key));
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) void " + wrapperName
            + "(" + parameter + " p0) { " + reference + " r = p0; (void)r; }\n";
        std::string error;
        bool verdict = true;
        {
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry bound;
            verdict = RequestGeneratedCxxWrapper(group, generatedTypeSource + wrapperSource,
                                                 wrapperName, "REFERENCE_BIND", bound, error,
                                                 incompleteTypes.empty());
        }
        const std::string line = verdict ? std::string() : FirstCxxErrorLine(error);
        const std::string message = line.empty() ? std::string()
            : std::format("no implicit conversion from '{}' binds '{}' (clang: {})",
                          parameter.ends_with(" &") ? parameter.substr(0, parameter.size() - 2)
                                                    : parameter,
                          reference, line);
        cxxRvalueRefBindVerdicts_.emplace(key, std::pair{ verdict, message });
        return message;
}

std::string LLVMBackend::DescribeCxxImplicitArgumentBlock(const NamedVariable& arg,
                                                          const TypeAndValue& param,
                                                          bool cxxByValueParam)
{
        const CxxArgConversion verdict = ClassifyCxxImplicitArgument(arg, param, cxxByValueParam);
        if (verdict == CxxArgConversion::ExplicitCtor)
        {
            TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
            std::string shape = ExplicitCxxConstructorBlocking(param.TypeName, { argType });
            if (shape.empty()) return {};
            // A class template specialization shows its CFlat spelling, not the mangled key.
            const std::string display = DisplayCxxClassName(param.TypeName);
            if (shape.starts_with(param.TypeName + "("))
                shape = display + shape.substr(param.TypeName.size());
            return std::format("C++ constructor '{}' is declared explicit, so it is not offered "
                               "as an implicit conversion here; spell the conversion out as "
                               "'{}(<argument>)'", shape, display);
        }
        if (verdict == CxxArgConversion::NonConstLvalueRef)
            return std::format("a user-defined conversion cannot bind to the non-const reference "
                               "parameter '{}&'; pass a named {} lvalue, or take the parameter by "
                               "value or by const reference", param.TypeName, param.TypeName);
        return {};
}

bool LLVMBackend::IsCxxContiguousViewSource(const NamedVariable& arg,
                                            const TypeAndValue& param,
                                            bool* useConstData,
                                            std::string* deducedElementType) const
{
        if (useConstData != nullptr) *useConstData = false;
        if (deducedElementType != nullptr) deducedElementType->clear();
        if (!param.IsArrayView || param.IsMove || param.IsUnique || param.IsOwningSink
            || arg.TypeAndValue.Pointer || arg.TypeAndValue.IsArrayView
            || arg.TypeAndValue.TypeName.empty() || !IsCxxRecord(arg.TypeAndValue.TypeName))
            return false;

        const CxxClassInfo* info = GetCxxClassInfo(arg.TypeAndValue.TypeName);
        bool hasData = false;
        bool hasConstData = false;
        bool hasMutableData = false;
        bool hasSize = false;
        std::string inferredElementType;
        bool conflictingDeducedElement = false;
        std::string expectedElement;
        const bool deduceElement = param.TypeName.empty();
        if (!deduceElement && !CxxSpellingForCflatType(param.TypeName, expectedElement))
            expectedElement = param.TypeName;
        auto compact = [](std::string text) {
            text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) {
                return std::isspace(c);
            }), text.end());
            if (text.rfind("class", 0) == 0) text.erase(0, 5);
            if (text.rfind("struct", 0) == 0) text.erase(0, 6);
            return text;
        };
        auto inspect = [&](const cflat_cinterop::RawCxxMember& raw) {
            if (raw.access != cflat_cinterop::AccessPublic
                || raw.kind != cflat_cinterop::RawCxxMember::Instance
                || raw.isDeleted || !raw.bindRefusal.empty()
                || raw.paramTypes.size() != 1)
                return;
            if (raw.name == "data")
            {
                std::string returned = compact(raw.retType);
                const size_t stars = std::count(returned.begin(), returned.end(), '*');
                const size_t expectedStars = 1 + (param.ElemPointer ? 1 : 0);
                returned.erase(std::remove(returned.begin(), returned.end(), '*'), returned.end());
                if (returned.rfind("const", 0) == 0) returned.erase(0, 5);
                bool elementMatches = returned == compact(expectedElement);
                std::string candidateElementType;
                if (deduceElement && deducedElementType != nullptr && stars == expectedStars)
                {
                    static const std::unordered_map<std::string, std::string> primitives = {
                        { "bool", "bool" },
                        { "float", "float" }, { "double", "double" },
                        { "longdouble", "longdouble" }, { "wchar_t", "wchar" },
                        { "char8_t", "c8" }, { "char16_t", "c16" }, { "char32_t", "c32" }
                    };
                    if (const char* integer = CxxCompactIntegerSpellingToCflat(returned))
                    {
                        candidateElementType = integer;
                    }
                    else if (auto it = primitives.find(returned); it != primitives.end())
                    {
                        candidateElementType = it->second;
                    }
                    else
                    {
                        for (const auto& [cflatName, cxxSpelling] : cxxCflatToCxxSpelling_)
                            if (compact(cxxSpelling) == returned)
                            {
                                candidateElementType = cflatName;
                                break;
                            }
                    }
                    if (!candidateElementType.empty())
                    {
                        if (inferredElementType.empty()) inferredElementType = candidateElementType;
                        else if (inferredElementType != candidateElementType)
                            conflictingDeducedElement = true;
                        elementMatches = !conflictingDeducedElement
                            && inferredElementType == candidateElementType;
                    }
                    else
                        elementMatches = false;
                }
                if (stars == expectedStars && elementMatches)
                {
                    hasData = true;
                    hasConstData = hasConstData || raw.isConst;
                    hasMutableData = hasMutableData || !raw.isConst;
                }
            }
            else if (raw.name == "size")
            {
                std::string result = compact(raw.retType);
                if (result.rfind("const", 0) == 0) result.erase(0, 5);
                if (CxxCompactIntegerSpellingToCflat(result) != nullptr
                    || result == "size_t" || result == "std::size_t")
                    hasSize = true;
            }
        };
        if (info != nullptr)
        {
            for (const auto& method : info->directMethods) inspect(method.raw);
        }
        std::string sourceSpelling;
        CxxSpellingForCflatType(arg.TypeAndValue.TypeName, sourceSpelling);
        for (const auto& [name, record] : cxxRecordEntries_)
        {
            std::string recordSpelling;
            const bool sameType = name == arg.TypeAndValue.TypeName
                || (!sourceSpelling.empty()
                    && CxxSpellingForCflatType(name, recordSpelling)
                    && SqueezeCxxSpelling(sourceSpelling) == SqueezeCxxSpelling(recordSpelling));
            if (sameType)
                for (const auto& raw : record.members) inspect(raw);
        }
        if (hasData && hasSize && useConstData != nullptr)
            *useConstData = hasConstData && hasMutableData;
        const bool matched = hasData && hasSize && !conflictingDeducedElement;
        if (matched && deducedElementType != nullptr)
            *deducedElementType = inferredElementType;
        if (deducedElementType != nullptr && !matched) deducedElementType->clear();
        return matched;
}

bool LLVMBackend::IsCxxDerivedToBaseValue(const TypeAndValue& from, const TypeAndValue& to,
                                          const NamedVariable* source) const
{
        const bool cxxReference = to.IsAlias && to.Pointer && !to.ElemPointer;
        if (from.Pointer || from.TypeName.empty() || to.TypeName.empty()
            || (to.Pointer && !cxxReference)) return false;
        if (from.TypeName == to.TypeName) return false;
        if (!IsCxxRecord(from.TypeName) || !IsCxxRecord(to.TypeName)) return false;
        uint64_t offset = 0;
        bool inaccessible = false;
        return FindCxxValueBaseOffset(from.TypeName, to.TypeName, offset, inaccessible, source);
}

bool LLVMBackend::IsCxxDerivedToBaseReferenceBinding(const TypeAndValue& from, const TypeAndValue& to,
                                                    const NamedVariable& arg) const
{
        if (to.ElemPointer) return false;
        // An lvalue reference binds exactly as before.
        if (!to.IsRvalueRef) return to.IsAlias && IsCxxDerivedToBaseValue(from, to, nullptr);
        // `Base&&` binds a derived prvalue only when the argument's rvalue-ness is proven; an
        // rvalue reference is never IsAlias (CInterop 4176), so it is checked as an alias here.
        if (!IsCxxRvalueReferenceArgument(arg)) return false;
        TypeAndValue target = to;
        target.IsAlias = true;
        return IsCxxDerivedToBaseValue(from, target, nullptr);
}

bool LLVMBackend::IsCxxSharedPtrUpcast(const TypeAndValue& from,
                                       const TypeAndValue& to) const
{
        if (from.Pointer || from.TypeName.empty() || to.TypeName.empty()) return false;
        // Cheap shape reject first: this runs per overload candidate, and demangling is not free.
        if (MangledBase(from.TypeName) != "std.shared_ptr"
            || MangledBase(to.TypeName) != "std.shared_ptr") return false;
        TypeSpelling fromSpelling;
        TypeSpelling toSpelling;
        if (!DemangleType(*this, from.TypeName, fromSpelling)
            || !DemangleType(*this, to.TypeName, toSpelling)
            || fromSpelling.base != "std.shared_ptr"
            || toSpelling.base != "std.shared_ptr"
            || fromSpelling.args.size() != 1 || toSpelling.args.size() != 1)
            return false;
        TypeAndValue sourceElement{ .TypeName = MangleType(*this, fromSpelling.args[0]) };
        TypeAndValue targetElement{ .TypeName = MangleType(*this, toSpelling.args[0]) };
        return IsCxxRecord(sourceElement.TypeName) && IsCxxRecord(targetElement.TypeName)
            && IsCxxBaseOf(targetElement.TypeName, sourceElement.TypeName);
}

void LLVMBackend::ConstructThroughCxxCtorWrapper(NamedVariable& arg, const NamedVariable& source,
                                                 const std::string& targetType,
                                                 const std::string& wrapperName,
                                                 llvm::Value* intoSlot)
{
        RefuseUnplannedCallbackConversion(source, targetType);
        llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = targetType });
        auto* wrapperSlot = intoSlot != nullptr ? intoSlot : CreateAlloca(objectType);
        NamedVariable self;
        self.Primary = wrapperSlot;
        self.BaseType = wrapperSlot->getType();
        self.TypeAndValue.TypeName = targetType;
        self.TypeAndValue.Pointer = true;
        self.IsRvalue = true;
        std::vector<NamedVariable> wrapperArguments = { self, source };
        CreateOverloadedFunctionCall(wrapperName, wrapperArguments);
        if (intoSlot == nullptr && IsForeignNontrivialCxxClass(targetType))
            RegisterOwnedStructTemp(wrapperSlot, targetType);
        NamedVariable built;
        built.Primary = CreateLoad(objectType, wrapperSlot);
        built.Storage = wrapperSlot;
        built.BaseType = objectType;
        built.TypeAndValue.TypeName = targetType;
        built.TypeAndValue.VariableName = arg.TypeAndValue.VariableName;
        built.IsRvalue = intoSlot == nullptr;
        arg = std::move(built);
}

llvm::Value* LLVMBackend::LoadCxxBaseSubobject(const NamedVariable& source, llvm::Value* value,
                                               const std::string& baseType)
{
        uint64_t offset = 0;
        bool inaccessible = false;
        if (!FindCxxValueBaseOffset(source.TypeAndValue.TypeName, baseType, offset, inaccessible,
                                    &source)
            || inaccessible)
            return nullptr;
        llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = baseType });
        if (objectType == nullptr || !objectType->isSized() || value == nullptr) return nullptr;
        llvm::Value* address = source.Storage;
        if (address == nullptr)
        {
            address = AllocaAtEntry(value->getType(), nullptr, "cxx.slice.src");
            builder->CreateStore(value, address);
        }
        return CreateLoad(objectType, EmitCxxBaseAdjust(address, offset));
}

llvm::Value* LLVMBackend::LoadCxxTrivialBaseCopy(const NamedVariable& source, llvm::Value* value,
                                                 const std::string& baseType, bool assignment)
{
        // clang refuses an ambiguous base subobject before any copy member is considered.
        if (IsCxxAmbiguousBase(source.TypeAndValue.TypeName, baseType))
        {
            RejectCxxAmbiguousBaseConversion(source.TypeAndValue.TypeName, baseType);
            return value;
        }
        // Only the implicit trivial, public, non-deleted copy member is a plain subobject copy;
        // anything else keeps the refusal (clang: deleted / private / implicitly deleted).
        const CxxClassInfo* info = GetCxxClassInfo(baseType);
        if (info == nullptr) return nullptr;
        const bool usable = assignment ? info->hasTrivialCopyAssign
            : info->hasTrivialCopyCtor && !info->hasDeletedCopyCtor;
        if (!usable) return nullptr;
        return LoadCxxBaseSubobject(source, value, baseType);
}

bool LLVMBackend::CxxSliceKeepsMove(const std::string& baseType) const
{
        // A deleted `B(B&&)` still wins for an rvalue (clang: call to deleted constructor).
        const CxxClassInfo* info = GetCxxClassInfo(baseType);
        return FindCxxMoveCtor(baseType) != nullptr || (info != nullptr && info->hasDeletedMoveCtor);
}

bool LLVMBackend::SelectsCxxNonCopyCtorForDerived(const std::string& baseType,
                                                  const NamedVariable& arg,
                                                  const TypeAndValue& derivedType,
                                                  bool allowScalarNarrowing)
{
        std::string why;
        const std::vector<NamedVariable> argVars = { arg };
        TryBindRefusedCxxMember(baseType, "__ctor", 1);
        const auto* ctor = SelectCxxConstructor(baseType, { derivedType }, why,
                                                /*allowNumericConversions*/ true, &argVars,
                                                /*allowExplicit*/ false, allowScalarNarrowing);
        return ctor != nullptr && !ctor->isCopyCtor && !ctor->isMoveCtor;
}

bool LLVMBackend::MaterializeImplicitCxxClassArgument(NamedVariable& arg,
                                                       const TypeAndValue& param,
                                                       llvm::Value* intoSlot,
                                                       bool allowTemplateClassConversion,
                                                       bool allowScalarNarrowing)
{
    // A function value converted to a C++ class is handed over.
    const NamedVariable source = arg;
    if (!MaterializeImplicitCxxClassArgumentImpl(arg, param, intoSlot, allowTemplateClassConversion,
                                                 allowScalarNarrowing))
        return false;
    RefuseUnplannedCallbackConversion(source, param.TypeName);
    return true;
}

bool LLVMBackend::MaterializeImplicitCxxClassArgumentImpl(NamedVariable& arg,
                                                           const TypeAndValue& param,
                                                           llvm::Value* intoSlot,
                                                           bool allowTemplateClassConversion,
                                                           bool allowScalarNarrowing)
{
        // Same decay as ClassifyCxxImplicitArgument: the unnamed `new T[n]` result converts as its T*.
        if (arg.TypeAndValue.IsArrayView && arg.TypeAndValue.Pointer && arg.Storage == nullptr
            && IsRawArrayResult(arg.Primary))
        {
            NamedVariable decayed = arg;
            decayed.TypeAndValue.IsArrayView = false;
            if (decayed.TypeAndValue.TypeName.empty())
                decayed.TypeAndValue.TypeName = decayed.InferSourceTypeName;
            if (!MaterializeImplicitCxxClassArgument(decayed, param, intoSlot,
                                                     allowTemplateClassConversion,
                                                     allowScalarNarrowing))
                return false;
            arg = std::move(decayed);
            return true;
        }
        if (IsRawPointerForCxxUniquePtr(param.TypeName, arg))
        {
            TypeAndValue classType{ .TypeName = param.TypeName };
            llvm::Type* objectType = GetType(classType);
            if (objectType == nullptr || !objectType->isSized()) return false;
            auto* adoptSlot = intoSlot != nullptr ? intoSlot : CreateAlloca(objectType);
            if (!TryAdoptRawPointerIntoCxxUniquePtr(param.TypeName, adoptSlot, arg,
                                                    "a call argument", &param))
                return false;
            // The temporary dies at the end of the full expression, moved-from or not.
            if (intoSlot == nullptr) RegisterOwnedStructTemp(adoptSlot, param.TypeName);
            NamedVariable adopted;
            adopted.Primary = CreateLoad(objectType, adoptSlot);
            adopted.Storage = adoptSlot;
            adopted.BaseType = objectType;
            adopted.TypeAndValue.TypeName = param.TypeName;
            adopted.IsRvalue = intoSlot == nullptr;
            adopted.IsExplicitMove = true;
            arg = std::move(adopted);
            return true;
        }
        // The literal 0 takes an int ctor when one exists, else the nullptr_t one.
        if (NamedVariable nullArg; ZeroLiteralAsNullptrArgument(arg,
                IsNullPointerConstantArgument(arg, true), *context, nullArg))
        {
            std::string intWhy;
            TypeAndValue intType{ .TypeName = "int" };
            const std::vector<NamedVariable> zeroVars = { arg };
            if (SelectCxxConstructor(param.TypeName, { intType }, intWhy,
                                     /*allowNumericConversions*/ true, &zeroVars,
                                     /*allowExplicit*/ false,
                                     /*allowScalarNarrowing*/ true) == nullptr
                && ClassifyCxxImplicitArgument(nullArg, param, /*cxxByValueParam*/ true)
                    == CxxArgConversion::Convertible)
                arg = std::move(nullArg);
        }
        TypeAndValue argType = InferImplicitCxxArgumentType(arg, *this);
        // A wrapped CFlat closure takes the same generated-constructor route as a shared_ptr upcast.
        const bool sharedPtrConversion = IsCxxSharedPtrUpcast(argType, param)
            || !arg.RareFields.get().CxxClosureSignature.empty();
        if (sharedPtrConversion)
        {
            TypeAndValue classType{ .TypeName = param.TypeName };
            llvm::Type* objectType = GetType(classType);
            if (objectType == nullptr || !objectType->isSized()) return false;
            NamedVariable source = arg;
            source.TypeAndValue = argType;
            source.TypeAndValue.VariableName.clear();
            std::string wrapperName;
            std::string wrapperError;
            if (!RequestCxxVariadicConstructor(param.TypeName, { source }, wrapperName,
                                               wrapperError))
                return false;
            auto* wrapperSlot = intoSlot != nullptr ? intoSlot : CreateAlloca(objectType);
            NamedVariable self;
            self.Primary = wrapperSlot;
            self.BaseType = wrapperSlot->getType();
            self.TypeAndValue.TypeName = param.TypeName;
            self.TypeAndValue.Pointer = true;
            self.IsRvalue = true;
            std::vector<NamedVariable> wrapperArguments{ self, source };
            ConvertCxxCtorThunkArguments(wrapperName, wrapperArguments);
            CreateOverloadedFunctionCall(wrapperName, wrapperArguments, false,
                                         DisplayCxxClassName(param.TypeName));
            if (intoSlot == nullptr && IsForeignNontrivialCxxClass(param.TypeName))
                RegisterOwnedStructTemp(wrapperSlot, param.TypeName);
            NamedVariable converted;
            converted.Primary = CreateLoad(objectType, wrapperSlot);
            converted.Storage = wrapperSlot;
            converted.BaseType = objectType;
            converted.TypeAndValue.TypeName = param.TypeName;
            converted.TypeAndValue.VariableName = arg.TypeAndValue.VariableName;
            converted.IsRvalue = intoSlot == nullptr;
            arg = std::move(converted);
            return true;
        }
        uint64_t baseOffset = 0;
        bool baseInaccessible = false;
        bool slicesToBase = IsCxxDerivedToBaseValue(argType, param, &arg)
            && FindCxxValueBaseOffset(argType.TypeName, param.TypeName, baseOffset, baseInaccessible,
                                      &arg)
            && !baseInaccessible;
        cxxVirtualBaseRefusal_.clear();     // unproven: clang's copy wrapper takes the source
        // A base ctor taking the derived type (`B(const D&)`) outranks the slice through B's copy.
        if (slicesToBase && SelectsCxxNonCopyCtorForDerived(param.TypeName, arg, argType,
                                                            allowScalarNarrowing))
            slicesToBase = false;
        if (slicesToBase && RejectCxxAmbiguousBaseConversion(argType.TypeName, param.TypeName))
        {
            // Refused (logged): a placeholder of the parameter type keeps the call's IR well-typed.
            TypeAndValue classType{ .TypeName = param.TypeName };
            if (llvm::Type* objectType = GetType(classType); objectType != nullptr)
            {
                arg.Primary = llvm::PoisonValue::get(objectType);
                arg.Storage = nullptr;
                arg.BaseType = objectType;
                arg.TypeAndValue.TypeName = param.TypeName;
            }
            return true;
        }
        if (slicesToBase)
        {
            argType.TypeName = param.TypeName;
            if (argType.IsMove && !CxxSliceKeepsMove(param.TypeName)) argType.IsMove = false;
        }
        std::string why;
        const std::vector<NamedVariable> argVars = { arg };
        TryBindRefusedCxxMember(param.TypeName, "__ctor", 1);
        // A literal 0 is no narrowing at all: it fits the char/short ctor, so the null tie is seen.
        const auto* ctor = SelectCxxConstructor(param.TypeName, { argType }, why,
                                                /*allowNumericConversions*/ true, &argVars,
                                                /*allowExplicit*/ false,
                                                allowScalarNarrowing
                                                    || IsNullPointerConstantArgument(arg, true));
        // No pointer ctor: a proven class pointer tests non-null, then converts through `T(bool)`.
        if (ctor == nullptr && arg.AllowCxxClassPointerBoolCtorConversion && argType.Pointer
            && !argType.ElemPointer && IsCxxRecord(argType.TypeName)
            && CxxClassPointerBoolCtor(param.TypeName, why) != nullptr)
        {
            llvm::Value* pointer = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
            if (pointer == nullptr || !pointer->getType()->isPointerTy()) return false;
            NamedVariable boolArg;
            boolArg.Primary = builder->CreateIsNotNull(pointer, "cxx.conv.ptr.bool");
            boolArg.BaseType = boolArg.Primary->getType();
            boolArg.TypeAndValue.TypeName = "bool";
            boolArg.IsRvalue = true;
            if (!MaterializeImplicitCxxClassArgument(boolArg, param, intoSlot,
                                                     allowTemplateClassConversion,
                                                     allowScalarNarrowing))
                return false;
            arg = std::move(boolArg);
            return true;
        }
        // A derived PRVALUE sliced to its base binds the base's move constructor (clang: one move).
        if (slicesToBase && ctor != nullptr && arg.IsRvalue && IsCxxRvalueReferenceArgument(arg))
            if (const auto* moveCtor = FindCxxMoveCtor(param.TypeName); moveCtor != nullptr)
                ctor = moveCtor;
        // A zero-literal tie (SCL(char) beside SCL(long)): clang's copy-init wrapper names it.
        const bool zeroTie = ctor == nullptr && IsNullPointerConstantArgument(arg, true)
            && why.starts_with("matches more than one constructor overload");
        // A derived rvalue (prvalue or `move d`) slices through the base's move constructor, as
        // clang binds B&& to the base subobject; a derived lvalue keeps the copy constructor.
        if (slicesToBase && IsCxxRvalueReferenceArgument(arg))
            if (const auto* moveCtor = FindCxxMoveCtor(param.TypeName);
                moveCtor != nullptr && !moveCtor->isDeleted && !moveCtor->linkageName.empty()
                && CheckCxxDemand(moveCtor->linkageName).empty())
                ctor = moveCtor;
        // A converting constructor TEMPLATE can outrank a listed non-identity pick.
        bool nullPointerCandidate = false;
        // A derived class value at a by-value base ctor parameter slices: clang's wrapper copies the base.
        const bool derivedCtorArg = ctor != nullptr && ctor->params.size() > 1
            && !ctor->params[1].Pointer && !ctor->params[1].IsAlias && !ctor->params[1].IsRvalueRef
            && IsCxxDerivedToBaseValue(argType, ctor->params[1], &arg);
        const bool clangResolves = !slicesToBase
            && CxxConstructorNeedsClangResolution(param.TypeName, ctor, { argType},
                                                   &argVars, /*allowExplicit*/ false,
                                                   &nullPointerCandidate);
        if (const std::string sink = CxxConstructorCopySinkError(ctor, argVars);
            !sink.empty())
            LogError(sink);
        if (ctor != nullptr && ctor->params.size() < 2 && !clangResolves) return false;

        TypeAndValue classType;
        classType.TypeName = param.TypeName;
        llvm::Type* objectType = GetType(classType);
        if (objectType == nullptr || !objectType->isSized()) return false;
        llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
        if (value == nullptr) return false;
        // No listed constructor, or a template that may outrank it: construct through the
        // generated copy-initializing C++ wrapper, which lets clang resolve the conversion.
        std::string wrapperName;
        std::string wrapperError;
        NamedVariable source = arg;
        source.TypeAndValue = argType;
        // A slice keeps the derived source type: the wrapper's `Base&&` then binds the base subobject
        // of the object (LowerAliasByPointerArg), not a cast of the derived value.
        if (slicesToBase) source.TypeAndValue = arg.TypeAndValue;
        source.TypeAndValue.VariableName.clear();
        const auto* info = GetCxxClassInfoWithConstructors(param.TypeName);
        // A non-const `operator T()` beats `T(const S&)` on an lvalue; copy-initialization
        // in the wrapper lets clang make that pick.
        const bool operatorBindsBetter = !argType.Pointer && !slicesToBase
            && CxxConversionOperatorBindsBetter(argType.TypeName, param.TypeName,
                                                   argType.IsConstObject() || argType.CxxConstRef());
        const size_t sourceTemplate = argType.TypeName.find('$');
        const size_t targetTemplate = param.TypeName.find('$');
        const bool bothTemplateSpecializations = sourceTemplate != std::string::npos
            && targetTemplate != std::string::npos;
        const bool plainClassPair = sourceTemplate == std::string::npos
            && targetTemplate == std::string::npos;
        const bool classTemplateConversion
            = (allowTemplateClassConversion || param.IsRvalueRef || param.CxxConstRef())
            && info != nullptr && info->hasCtorTemplate
            && (bothTemplateSpecializations || plainClassPair)
            && IsCxxRecord(argType.TypeName);
        const bool byValueClassParam = !param.Pointer && !param.IsCxxRef();
        // A source `operator X()` can be the only route into a by-value or reference parameter.
        const bool operatorOnly = ctor == nullptr && !slicesToBase && !argType.Pointer
            && (byValueClassParam || param.IsRvalueRef || param.CxxConstRef())
            && IsCxxRecord(argType.TypeName)
            && HasImplicitClassConversionOperator(argType.TypeName, false, cxxOperatorClassRefConversion);
        const bool unnamedEnumTemplateSelection = CxxUnnamedEnumTemplateArgument(param.TypeName, arg);
        const bool defaultedCtorTie = HasDefaultedCxxConstructorTie(
            param.TypeName, { argType }, /*allowExplicit*/ false);
        // A slice with no listed constructor is the implicit base copy: clang's wrapper builds it.
        const bool sliceByWrapper = slicesToBase && ctor == nullptr;
        const bool wrapped = (sliceByWrapper || info != nullptr)
            && (sliceByWrapper || operatorBindsBetter || classTemplateConversion || operatorOnly || zeroTie
                || defaultedCtorTie || derivedCtorArg
                || unnamedEnumTemplateSelection
                || ((ctor == nullptr || clangResolves)
                    && (info->constructors.empty()
                        || (info->hasCtorTemplate && !IsCxxRecord(argType.TypeName))
                        || CxxCtorForwardsScalarReference(param.TypeName, { argType })
                        || nullPointerCandidate)))
            && RequestCxxVariadicConstructor(param.TypeName, { source }, wrapperName,
                                             wrapperError, /*copyInit*/ true);
        // Clang's pick, or the listed pick called directly, failed to instantiate its body.
        if (!wrapped && wrapperError.starts_with("clang: "))
        {
            LogError(wrapperError);
            return false;
        }
        if (!wrapped)
            if (std::string refusal = CxxConstructorBodyRefusalError(ctor); !refusal.empty())
            {
                LogError(refusal);
                return false;
            }
        if (!wrapped && (nullPointerCandidate || zeroTie) && !wrapperError.empty())
            LogError(wrapperError);
        // A scalar-reference overload set has no listed fallback: clang's refusal stands.
        if (!wrapped && (ctor == nullptr || ctor->params.size() < 2
                         || CxxCtorForwardsScalarReference(param.TypeName, { argType })
                         || nullPointerCandidate))
            return false;
        if (wrapped)
        {
            ConstructThroughCxxCtorWrapper(arg, source, param.TypeName, wrapperName, intoSlot);
            return true;
        }

        llvm::Type* constructorType = GetType(ctor->params[1]);
        if (constructorType == nullptr) return false;
        auto sameScalarCxxType = [&](const std::string& left, const std::string& right) {
            std::string leftSpelling;
            std::string rightSpelling;
            return CxxSpellingForCflatType(left, leftSpelling)
                && CxxSpellingForCflatType(right, rightSpelling)
                && SqueezeCxxSpelling(leftSpelling) == SqueezeCxxSpelling(rightSpelling);
        };
        bool refPointerBound = false;
        if (slicesToBase)
        {
            // The base copy ctor takes a reference: point it at the base subobject of the
            // derived value (stored to a temp when the value is not already addressable).
            if (!constructorType->isPointerTy()) return false;
            llvm::Value* address = arg.Storage;
            if (address == nullptr)
            {
                address = AllocaAtEntry(value->getType(), nullptr, "cxx.slice.arg");
                builder->CreateStore(value, address);
            }
            value = EmitCxxBaseAdjust(address, baseOffset);
        }
        else if (arg.Storage != nullptr && !arg.TypeAndValue.Pointer
                 && ctor->params[1].Pointer && !ctor->params[1].ElemPointer
                 && (ctor->params[1].IsAlias || ctor->params[1].IsRvalueRef)
                 && IsCxxRecord(argType.TypeName)
                 && sameScalarCxxType(ctor->params[1].TypeName, argType.TypeName))
        {
            // A class reference parameter binds the source OBJECT, as `T(u)` does: a bitwise
            // copy would let `T(U&&)` steal from a copy while the source keeps its resources.
            value = arg.Storage;
        }
        else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                 load != nullptr && !arg.TypeAndValue.Pointer && ctor->params[1].Pointer
                 && !ctor->params[1].ElemPointer && ctor->params[1].IsAlias
                 && constructorType->isPointerTy() && !IsCxxRvalueReferenceArgument(arg)
                 && (load->getType()->isIntegerTy() || load->getType()->isFloatingPointTy())
                 && sameScalarCxxType(ctor->params[1].TypeName, argType.TypeName))
        {
            // A scalar lvalue binds `T&` / `const T&` to its own slot, as `T(x)` does in C++.
            value = load->getPointerOperand();
        }
        else if (arg.TypeAndValue.Pointer && constructorType->isPointerTy()
                 && ctor->params[1].IsCxxRefToPointer && ctor->params[1].IsAlias
                 && !ctor->params[1].IsRvalueRef)
        {
            if (!ctor->params[1].CxxConstRef())
            {
                // A non-const `T*&` binds the argument's own pointer slot (a write must reach
                // it); only an lvalue of exactly that pointer type can bind, as in C++.
                llvm::Value* slotOfArg = arg.Storage;
                if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                    slotOfArg == nullptr && load != nullptr && !arg.IsRvalue
                    && !IsCxxRvalueReferenceArgument(arg))
                    slotOfArg = load->getPointerOperand();
                if (slotOfArg == nullptr || !argType.Pointer || argType.ElemPointer
                    || ctor->params[1].ElemPointer
                    || IsCxxDerivedToBasePointer(argType, ctor->params[1])
                    || IsCxxDerivedToClangBasePointer(argType, ctor->params[1])
                    || !sameScalarCxxType(ctor->params[1].TypeName, argType.TypeName))
                    return false;
                value = slotOfArg;
            }
            else
            {
                // A const reference to a pointer binds the address of a pointer temporary. A
                // derived pointer is converted to the base (null-preserving) BEFORE the store.
                if (!source.TypeAndValue.ElemPointer && ctor->params[1].Pointer
                    && (IsCxxDerivedToBasePointer(source.TypeAndValue, ctor->params[1])
                        || IsCxxDerivedToClangBasePointer(source.TypeAndValue, ctor->params[1])))
                {
                    value = LowerCxxPointerToBase(source.TypeAndValue.TypeName,
                                                  ctor->params[1].TypeName, false, value,
                                                  SpellType(*this, source.TypeAndValue),
                                                  SpellType(*this, ctor->params[1]),
                                                  "the argument");
                    if (value == nullptr) return false;
                }
                auto* temp = AllocaAtEntry(value->getType(), nullptr, "cxx.conv.refptr");
                builder->CreateStore(value, temp);
                value = temp;
            }
            refPointerBound = true;
        }
        else if (value->getType() != constructorType)
        {
            if (constructorType->isPointerTy() && !value->getType()->isPointerTy())
            {
                // LLVM opaque pointers hide the referred-to type of a C++ T&& parameter.
                // Materialize scalar conversions in the constructor's nominal T type, not in
                // the source literal's narrow type, or the C++ constructor reads past the temp.
                if (value->getType()->isIntegerTy())
                {
                    TypeAndValue referred = ctor->params[1];
                    referred.Pointer = false;
                    referred.ElemPointer = false;
                    referred.PointerDepth = 0;
                    referred.IsRvalueRef = false;
                    if (llvm::Type* referredType = GetType(referred);
                        referredType != nullptr && referredType->isIntegerTy())
                    {
                        value = CreateCast(value, referredType,
                            arg.TypeAndValue.IsUnsignedInteger() == -1, referred.IsUnsignedInteger() != -1);
                    }
                }
                auto* temp = AllocaAtEntry(value->getType(), nullptr, "cxx.conv.refarg");
                builder->CreateStore(value, temp);
                value = temp;
            }
            else
            {
                // Implicit converting constructor: a floating argument into an integer
                // parameter is refused (ruling 2026-10-13). Explicit casts stay legal.
                RefuseImplicitFloatToInt(value, constructorType,
                                         ctor->params.size() > 1 && ctor->params[1].IsUnsignedInteger() != -1);
                value = Upconvert(value, constructorType,
                                  arg.TypeAndValue.IsUnsignedInteger() != -1);
                if (value->getType() != constructorType)
                    value = CreateCast(value, constructorType);
            }
        }

        auto* slot = intoSlot != nullptr ? intoSlot : CreateAlloca(objectType);
        const bool derivedPointerCtorArg = !refPointerBound && source.TypeAndValue.Pointer
            && ctor->params.size() > 1 && ctor->params[1].Pointer
            && !source.TypeAndValue.ElemPointer
            && (IsCxxDerivedToBasePointer(source.TypeAndValue, ctor->params[1])
                || IsCxxDerivedToClangBasePointer(source.TypeAndValue, ctor->params[1]));
        const bool byValueCxxParameterCopiesSource = ctor->params.size() > 1
            && !ctor->params[1].IsCxxRef()
            && IsForeignNontrivialCxxClass(ctor->params[1].TypeName)
            && (!source.IsRvalue || (source.IsExplicitMove && source.Storage != nullptr));
        const std::vector<NamedVariable> ctorArgVars{ source };
        if (!EmitCxxStructorCall(param.TypeName, *ctor, slot, { value },
                                 (derivedPointerCtorArg || byValueCxxParameterCopiesSource)
                                     ? &ctorArgVars : nullptr)) return false;
        if (intoSlot == nullptr && IsForeignNontrivialCxxClass(param.TypeName))
            RegisterOwnedStructTemp(slot, param.TypeName);

        NamedVariable converted;
        converted.Primary = CreateLoad(objectType, slot);
        converted.Storage = slot;
        converted.BaseType = objectType;
        converted.TypeAndValue.TypeName = param.TypeName;
        converted.TypeAndValue.VariableName = arg.TypeAndValue.VariableName;
        converted.IsRvalue = intoSlot == nullptr;
        arg = std::move(converted);
        return true;
}

bool LLVMBackend::HasImplicitClassConversionOperator(const std::string& sourceType,
                                                     bool includePointerTargets,
                                                     bool includeClassReferenceTargets)
{
        std::set<std::string> visited;
        auto hasOperator = [&](auto&& self, const std::string& type) -> bool {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            if (record->second.hasConversionTemplate) return true;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                TypeAndValue returnType;
                if (!MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true)
                    || returnType.IsPrimitive() || returnType.ElemPointer)
                    continue;
                // A class reference result is pointer-shaped and not IsAlias; its raw spelling
                // carries the '&' (no '*': a `T*&` result is a pointer reference, not a class).
                const bool classReferenceResult = includeClassReferenceTargets && returnType.Pointer
                    && IsCxxRecord(returnType.TypeName)
                    && member.retType.find('&') != std::string::npos
                    && member.retType.find('*') == std::string::npos;
                if (includePointerTargets || !returnType.Pointer || returnType.IsAlias
                    || classReferenceResult)
                    return true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && self(self, base.name))
                    return true;
            return false;
        };
        return hasOperator(hasOperator, sourceType);
}

// HJBUILT: a scalar conversion function (`operator int() &`, `operator int&&() &&`) of the class.
bool LLVMBackend::HasImplicitScalarConversionOperator(const std::string& sourceType)
{
        std::set<std::string> visited;
        auto hasOperator = [&](auto&& self, const std::string& type) -> bool {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                TypeAndValue returnType;
                if (MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true)
                    && returnType.IsPrimitive() && !returnType.Pointer && !returnType.ElemPointer)
                    return true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && self(self, base.name))
                    return true;
            return false;
        };
        return hasOperator(hasOperator, sourceType);
}

// A '*' inside a template argument list (`Box<int *>`) belongs to the argument: only the '*'s after
// the last '>' make the spelling a pointer, as MapCTypeToTypeAndValueImpl counts them.
static bool HasDeclaratorStar(const std::string& spelling)
{
        const size_t close = spelling.rfind('>');
        return spelling.find('*', close == std::string::npos ? 0 : close + 1) != std::string::npos;
}

bool LLVMBackend::HasImplicitClassConversionTo(const std::string& sourceType, const std::string& targetType)
{
        std::set<std::string> visited;
        auto hasOperator = [&](auto&& self, const std::string& type) -> bool {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                TypeAndValue returnType;
                if (!MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true)) continue;
                // A reference return converts by value too; a derived result converts to its base.
                const std::string result = ResolveTypeAlias(returnType.TypeName);
                // A C++ reference maps to Pointer with no '*' in its spelling; a pointer has one.
                if (!HasDeclaratorStar(member.retType) && !returnType.ElemPointer
                    && (result == ResolveTypeAlias(targetType) || IsCxxBaseOf(targetType, result)))
                    return true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && self(self, base.name))
                    return true;
            return false;
        };
        return hasOperator(hasOperator, sourceType);
}

// A clang pointer spelling split into its base and per-level cv: cv[0] is the base object, cv[i] the
// i-th pointer object counted from the base, so cv.size() - 1 is the depth; the outermost pointer
// object is cv.back() and no conversion looks at it. Template arguments keep their '*'s.
enum : unsigned { kCvConst = 1, kCvVolatile = 2 };
struct PointerSpelling
{
        std::string base;
        std::vector<unsigned> cv;
        std::string arraySuffix;
        bool ok = false;
};

static bool IsSpellingWordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

// The cv bit for a whole `const` / `volatile` word at spelling[i], else 0; len gets the word length.
static unsigned CvWordAt(const std::string& spelling, size_t i, size_t& len)
{
        static const std::pair<std::string_view, unsigned> words[] = {{"const", kCvConst}, {"volatile", kCvVolatile}};
        for (const auto& [word, bit] : words)
                if (spelling.compare(i, word.size(), word) == 0
                    && (i + word.size() == spelling.size() || !IsSpellingWordChar(spelling[i + word.size()])))
                {
                        len = word.size();
                        return bit;
                }
        return 0;
}

static PointerSpelling ParsePointerSpelling(const std::string& spelling)
{
        PointerSpelling out;
        size_t prefixStar = std::string::npos;
        size_t groupOpen = std::string::npos;
        size_t groupStar = std::string::npos;
        size_t groupEnd = std::string::npos;
        std::string arraySuffix;
        int angle = 0;
        for (size_t i = 0; i < spelling.size(); ++i)
        {
                if (spelling[i] == '<') ++angle;
                else if (spelling[i] == '>') --angle;
                else if (spelling[i] == '(' && angle == 0)
                {
                        size_t candidate = i + 1;
                        while (candidate < spelling.size() && spelling[candidate] == ' ') ++candidate;
                        if (candidate == spelling.size() || spelling[candidate] != '*') return out;
                        groupOpen = i;
                        groupStar = candidate;
                        groupEnd = spelling.find(')', groupStar + 1);
                        if (groupEnd == std::string::npos) return out;
                        arraySuffix = spelling.substr(groupEnd + 1);
                        std::erase(arraySuffix, ' ');
                        if (arraySuffix.empty()) return out;
                        int brackets = 0;
                        for (char c : arraySuffix)
                        {
                                if (brackets == 0 && c != '[') return out;
                                if (c == '[') ++brackets;
                                else if (c == ']' && --brackets < 0) return out;
                        }
                        if (brackets != 0) return out;
                        break;
                }
                else if (spelling[i] == '*' && angle == 0 && prefixStar == std::string::npos)
                {
                        prefixStar = i;
                }
        }
        if (groupOpen == std::string::npos && prefixStar == std::string::npos) return out;
        const size_t baseEnd = prefixStar != std::string::npos ? prefixStar : groupOpen;
        std::string head = spelling.substr(0, baseEnd);
        while (!head.empty() && head.back() == ' ') head.pop_back();
        unsigned baseCv = 0;
        for (size_t len = 0;;)
        {
                const unsigned bit = CvWordAt(head, 0, len);
                if (!bit || len == head.size() || head[len] != ' ') break;
                baseCv |= bit;
                head.erase(0, len + 1);
        }
        out.cv.push_back(baseCv);
        if (head.empty()) return out;
        out.base = head;
        out.arraySuffix = std::move(arraySuffix);
        auto parsePointerLevels = [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end;)
            {
                size_t len = 0;
                if (spelling[i] == ' ') ++i;
                else if (spelling[i] == '*') { out.cv.push_back(0); ++i; }
                else if (const unsigned bit = CvWordAt(spelling, i, len))
                {
                    out.cv.back() |= bit;
                    i += len;
                }
                else return false;
            }
            return true;
        };
        if (prefixStar != std::string::npos
            && !parsePointerLevels(prefixStar, groupOpen == std::string::npos
                ? spelling.size() : groupOpen))
                return out;
        if (groupOpen != std::string::npos && !parsePointerLevels(groupStar, groupEnd))
                return out;
        if (out.cv.size() < 2) return out;
        out.ok = true;
        return out;
}

// [conv.qual]: a source pointer converts to a target of the same depth when no cv is dropped, and
// cv is added at a level only if every level between it and the outermost pointer is const too.
static bool QualificationConverts(const std::vector<unsigned>& source, const std::vector<unsigned>& target)
{
        const size_t levels = target.size() - 1;
        for (size_t i = 0; i < levels; ++i)
        {
                if (source[i] & ~target[i]) return false;
                if (source[i] == target[i]) continue;
                for (size_t j = i + 1; j < levels; ++j)
                        if (!(target[j] & kCvConst)) return false;
        }
        return true;
}

static bool ArraySuffixConverts(const std::string& source, const std::string& target)
{
        if (source == target) return true;
        if (!target.starts_with("[]") || !source.starts_with('[')) return false;
        const size_t sourceClose = source.find(']');
        if (sourceClose <= 1 || sourceClose == std::string::npos
            || source.substr(sourceClose + 1) != target.substr(2))
                return false;
        return std::all_of(source.begin() + 1, source.begin() + sourceClose,
                           [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool LLVMBackend::HasImplicitPointerConversionTo(const std::string& sourceType, const std::string& elementSpelling)
{
        const PointerSpelling element = ParsePointerSpelling(elementSpelling);
        if (!element.ok) return false;
        const size_t elementDepth = element.cv.size() - 1;
        const bool voidTarget = element.base == "void";
        std::string target;
        if (!voidTarget)
        {
                LLVMBackend::TypeAndValue mappedTarget;
                if (!MapCTypeToTypeAndValue(element.base, mappedTarget, true)
                    || mappedTarget.Pointer || mappedTarget.ElemPointer || mappedTarget.TypeName.empty())
                        return false;
                EnsureCxxRecordProjected(mappedTarget.TypeName, false);
                target = ResolveTypeAlias(mappedTarget.TypeName);
        }
        std::set<std::string> visited;
        auto hasOperator = [&](auto&& self, const std::string& type) -> bool {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                // The clang spelling of the result: `[cv] P *...` with an optional `&`.
                std::string spelled = member.retType;
                while (!spelled.empty() && (spelled.back() == '&' || spelled.back() == ' ')) spelled.pop_back();
                const PointerSpelling result = ParsePointerSpelling(spelled);
                if (!result.ok) continue;
                const size_t resultDepth = result.cv.size() - 1;
                if (voidTarget && elementDepth == 1)
                {
                        LLVMBackend::TypeAndValue mapped;
                        if (!MapCTypeToTypeAndValue(result.base, mapped, true)
                            || mapped.Pointer || mapped.ElemPointer || mapped.TypeName.empty())
                                continue;
                        // [conv.ptr]: `[cv] void *` takes a pointer whose pointee is no more const than it is.
                        if (result.cv[resultDepth - 1] & ~element.cv[0]) continue;
                        return true;
                }
                if (resultDepth != elementDepth
                    || !ArraySuffixConverts(result.arraySuffix, element.arraySuffix)
                    || !QualificationConverts(result.cv, element.cv))
                        continue;
                if (voidTarget)
                {
                        if (result.base == "void") return true;
                        continue;
                }
                LLVMBackend::TypeAndValue mapped;
                if (!MapCTypeToTypeAndValue(result.base, mapped, true)
                    || mapped.Pointer || mapped.ElemPointer || mapped.TypeName.empty())
                        continue;
                const std::string resultClass = ResolveTypeAlias(mapped.TypeName);
                if (resultDepth > 1 || !element.arraySuffix.empty())
                {
                        if (resultClass == target) return true;
                        continue;
                }
                // A private/protected base keeps the element viable (clang picks the list ctor);
                // the access error is refused at the element conversion.
                uint64_t offset = 0;
                bool inaccessible = false;
                if (FindCxxBaseOffset(resultClass, target, offset, inaccessible) || inaccessible) return true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && self(self, base.name))
                    return true;
            return false;
        };
        return hasOperator(hasOperator, sourceType);
}

// A function or member-function pointer spelling without its `noexcept` (spaces ignored).
static std::string FunctionPointerKey(std::string spelling, bool& isNoexcept)
{
        while (!spelling.empty() && spelling.back() == ' ') spelling.pop_back();
        isNoexcept = spelling.ends_with("noexcept");
        if (isNoexcept) spelling.resize(spelling.size() - 8);
        std::erase(spelling, ' ');
        return spelling;
}

bool LLVMBackend::HasImplicitFunctionPointerConversionTo(const std::string& sourceType,
                                                         const std::string& functionPointer)
{
        bool wantNoexcept = false;
        const std::string wanted = FunctionPointerKey(functionPointer, wantNoexcept);
        std::set<std::string> visited;
        auto hasOperator = [&](auto&& self, const std::string& type) -> bool {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                bool resultNoexcept = false;
                const std::string key = FunctionPointerKey(member.retType, resultNoexcept);
                // [conv.fctptr]: a noexcept function pointer converts to a plain one, never the reverse.
                if (key == wanted && (resultNoexcept || !wantNoexcept)) return true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && self(self, base.name))
                    return true;
            return false;
        };
        return hasOperator(hasOperator, sourceType);
}

std::string LLVMBackend::CxxSourceOperatorResultClass(const std::string& sourceType,
                                                      const std::string& targetType)
{
        std::set<std::string> visited;
        std::set<std::string> results;
        bool unknown = false;
        auto collect = [&](auto&& self, const std::string& type) -> void {
            if (!visited.insert(type).second) return;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return;
            if (record->second.hasConversionTemplate) unknown = true;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                TypeAndValue returnType;
                if (!MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true)
                    || returnType.TypeName.empty() || !IsCxxRecord(returnType.TypeName)
                    || member.retType.find('*') != std::string::npos)
                    continue;
                const std::string result = ResolveTypeAlias(returnType.TypeName);
                if (result == ResolveTypeAlias(targetType) || IsCxxBaseOf(targetType, result))
                    results.insert(result);
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic) self(self, base.name);
        };
        collect(collect, sourceType);
        return !unknown && results.size() == 1 ? *results.begin() : std::string();
}

/*
 * Does `sourceType` reach `targetType` through an implicit by-value `operator targetType()`, with no
 * reference-returning operator to it and no conversion template? Only then is the converted object a
 * fresh prvalue the caller can own (a `T&` referent keeps the wrapper path).
 */
bool LLVMBackend::CxxByValueOperatorReachesClass(const std::string& sourceType,
                                                 const std::string& targetType)
{
        const std::string target = ResolveTypeAlias(targetType);
        std::set<std::string> visited;
        bool byValue = false;
        bool other = false;
        auto collect = [&](auto&& self, const std::string& type) -> void {
            if (!visited.insert(type).second) return;
            EnsureCxxRecordProjected(type, false);
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return;
            if (record->second.hasConversionTemplate) other = true;
            for (const auto& member : Pin(record->second.members))
            {
                if (!member.isConversion || member.isExplicit || member.isDeleted) continue;
                TypeAndValue returnType;
                if (!MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true)
                    || returnType.TypeName.empty()
                    || ResolveTypeAlias(returnType.TypeName) != target)
                    continue;
                if (member.retType.find_first_of("&*") != std::string::npos) other = true;
                else byValue = true;
            }
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic) self(self, base.name);
        };
        collect(collect, sourceType);
        return byValue && !other;
}

/*
 * ADLCONV: build each by-value class argument a selected implicit-conversion wrapper would have
 * converted inside its own body, as `T t = arg;` in caller-owned storage destroyed at the end of
 * the caller's full-expression. Emits nothing unless every slot's copy-init wrapper binds.
 */
bool LLVMBackend::MaterializeCxxUdcByValueArguments(const std::string& wrapperName,
                                                    std::vector<NamedVariable>& arguments)
{
        auto slots = cxxUdcByValueClassArgs_.find(wrapperName);
        if (slots == cxxUdcByValueClassArgs_.end()) return false;
        struct Plan { size_t index; NamedVariable source; std::string target; std::string ctor; };
        std::vector<Plan> plans;
        for (const auto& [index, target] : slots->second)
        {
            if (index >= arguments.size()) return false;
            llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = target });
            if (objectType == nullptr || !objectType->isSized()) return false;
            NamedVariable source = arguments[index];
            source.TypeAndValue = InferImplicitCxxArgumentType(arguments[index], *this);
            source.TypeAndValue.VariableName.clear();
            std::string ctor;
            std::string error;
            if (!RequestCxxVariadicConstructor(target, { source }, ctor, error, /*copyInit*/ true))
                return false;
            plans.push_back({ index, std::move(source), target, std::move(ctor) });
        }
        for (const Plan& plan : plans)
            ConstructThroughCxxCtorWrapper(arguments[plan.index], plan.source, plan.target, plan.ctor,
                                           nullptr);
        return true;
}

bool LLVMBackend::HasDeletedConvertingCtor(const std::string& targetType)
{
        // Deleted constructors never reach the ranked table, so read the raw record members.
        // Any deleted non-explicit one-argument constructor (template included) can win a pick
        // CFlat's ranking cannot see, so clang decides for every class source of this target.
        EnsureCxxRecordProjected(targetType, false);
        auto record = cxxRecordEntries_.find(targetType);
        if (record == cxxRecordEntries_.end()) return false;
        for (const auto& member : Pin(record->second.members))
            if (member.kind == cflat_cinterop::RawCxxMember::Constructor && member.isDeleted
                && !member.isExplicit && !member.isCopyCtor && !member.isMoveCtor
                && member.paramTypes.size() == 2)
                return true;
        for (const auto& tmpl : record->second.ctorTemplates)
            if (tmpl.isDeleted && !tmpl.isExplicit && !tmpl.paramTypes.empty())
                return true;
        return false;
}

bool LLVMBackend::HasCxxImplicitConvertingCtor(const std::string& targetType, bool fromScalar)
{
        EnsureCxxRecordProjected(targetType, false);
        auto record = cxxRecordEntries_.find(targetType);
        if (record == cxxRecordEntries_.end()) return false;
        for (const auto& ctor : record->second.ctorTemplates)
            if (!ctor.isExplicit && !ctor.isDeleted && !ctor.paramTypes.empty()) return true;
        for (const auto& member : Pin(record->second.members))
        {
            // paramTypes[0] is the implicit object; [1] the one argument, the rest defaulted.
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor || member.isExplicit
                || member.isDeleted || (fromScalar && member.firstParamIsClass)
                || member.paramTypes.size() < 2)
                continue;
            bool oneArgument = true;
            for (size_t n = 2; oneArgument && n < member.paramTypes.size(); ++n)
                if ((n >= member.defaultArgs.size() || member.defaultArgs[n].kind.empty())
                    && !member.paramTypes[n].ends_with("..."))
                    oneArgument = false;
            if (oneArgument) return true;
        }
        return false;
}



LLVMBackend::CxxTernaryVerdict LLVMBackend::ClassifyCxxTernary(const TypeAndValue& trueArm,
                                                               CxxArmCategory trueCategory,
                                                               const TypeAndValue& falseArm,
                                                               CxxArmCategory falseCategory)
{
        const bool trueIsPrvalue = trueCategory == CxxArmCategory::Prvalue;
        const bool falseIsPrvalue = falseCategory == CxxArmCategory::Prvalue;
        CxxTernaryVerdict verdict;
        if (trueArm.IsArrayView || falseArm.IsArrayView || trueArm.IsInterface || falseArm.IsInterface
            || trueArm.IsUnique || falseArm.IsUnique)
            return verdict;
        const std::string trueName = ResolveTypeAlias(trueArm.TypeName);
        const std::string falseName = ResolveTypeAlias(falseArm.TypeName);
        const bool trueNullptr = trueArm.IsCxxNullptrT;
        const bool falseNullptr = falseArm.IsCxxNullptrT;
        const bool nullptrClassPair = trueNullptr != falseNullptr
            && ((trueNullptr && IsCxxRecord(falseName))
                || (falseNullptr && IsCxxRecord(trueName)));
        if (!nullptrClassPair
            && (trueName.empty() || falseName.empty()
                || !IsCxxRecord(trueName) || !IsCxxRecord(falseName)))
            return verdict;
        auto isPlainClassPointer = [&](const TypeAndValue& arm, const std::string& name) {
            return arm.Pointer && !arm.IsRvalueRef && !arm.ElemPointer
                && arm.PointerDepth <= 1 && IsCxxRecord(name);
        };
        const bool truePointer = isPlainClassPointer(trueArm, trueName);
        const bool falsePointer = isPlainClassPointer(falseArm, falseName);
        const bool pointerClassPair = truePointer != falsePointer
            && (trueArm.Pointer || falseArm.Pointer);
        if ((trueArm.Pointer || falseArm.Pointer) && !pointerClassPair)
            return verdict;
        const bool trueConst = truePointer ? trueArm.PointeeConstBit() : CxxTernaryArmConst(trueArm);
        const bool falseConst = falsePointer ? falseArm.PointeeConstBit() : CxxTernaryArmConst(falseArm);
        if (trueName == falseName && !pointerClassPair)
        {
            if (trueCategory == falseCategory)
                verdict.kind = trueCategory == CxxArmCategory::Lvalue
                    ? CxxTernaryVerdict::Kind::LvalueRef
                    : trueCategory == CxxArmCategory::Xvalue
                        ? CxxTernaryVerdict::Kind::XvalueRef
                        : CxxTernaryVerdict::Kind::Prvalue;
            else
                verdict.kind = CxxTernaryVerdict::Kind::Prvalue;
            // The composite cv is the union of both arms. The selected arm supplies the metadata.
            verdict.resultIsTrue = trueConst || !falseConst;
            verdict.resultIsClass = true;
            return verdict;
        }
        auto armKey = [&](const TypeAndValue& arm, const std::string& name, bool isConst,
                          CxxArmCategory category) {
            return name + (arm.IsCxxNullptrT ? "|nullptr|"
                : arm.Pointer ? std::format("|ptr{}|", arm.PointerDepth) : "|obj|")
                + (isConst ? "const|" : "|") + CxxArmCategoryTag(category);
        };
        const std::string key = armKey(trueArm, trueName, trueConst, trueCategory) + "|"
            + armKey(falseArm, falseName, falseConst, falseCategory);
        if (auto known = cxxTernaryVerdicts_.find(key); known != cxxTernaryVerdicts_.end())
            return known->second;
        std::string trueSpelling;
        std::string falseSpelling;
        if (trueNullptr) trueSpelling = "decltype(nullptr)";
        else if (!CxxSpellingForCflatType(trueName, trueSpelling)) return verdict;
        if (falseNullptr) falseSpelling = "decltype(nullptr)";
        else if (!CxxSpellingForCflatType(falseName, falseSpelling)) return verdict;
        CxxRequestGroup group;
        if (nullptrClassPair)
        {
            const std::string& className = trueNullptr ? falseName : trueName;
            auto owner = cxxTypeOwnerGroup_.find(className);
            if (owner == cxxTypeOwnerGroup_.end()) return verdict;
            group = MakeCxxClassRequestGroup(owner->second, className);
        }
        else
        {
            auto trueOwner = cxxTypeOwnerGroup_.find(trueName);
            auto falseOwner = cxxTypeOwnerGroup_.find(falseName);
            if (trueOwner == cxxTypeOwnerGroup_.end() || falseOwner == cxxTypeOwnerGroup_.end())
                return verdict;
            group = MakeCxxClassRequestGroup(trueOwner->second, trueName,
                                             CxxTypeOwnerGroupsOf({ falseName }));
        }
        if (group.headers.empty()) return verdict;
        const std::string trueCv = (trueConst ? "const " : "") + trueSpelling
            + (truePointer ? " *" : "");
        const std::string falseCv = (falseConst ? "const " : "") + falseSpelling
            + (falsePointer ? " *" : "");
        // Declared names are per pair: every probe of one TU shares the declarations' scope.
        const uint64_t pairHash = HashWrapperKey(key);
        const std::string trueCall = std::format("__cflat_ternary_pv_t_{:016x}", pairHash);
        const std::string falseCall = std::format("__cflat_ternary_pv_f_{:016x}", pairHash);
        std::string decls;
        if (trueIsPrvalue && !truePointer) decls += trueCv + " " + trueCall + "(); ";
        if (falseIsPrvalue && !falsePointer) decls += falseCv + " " + falseCall + "(); ";
        // An xvalue arm is the caller's object cast to an rvalue reference, never a temporary.
        auto armExpr = [](CxxArmCategory category, const std::string& call,
                          const std::string& cv, const char* object, bool pointer) {
            if (pointer) return std::string(object);
            if (category == CxxArmCategory::Prvalue) return call + "()";
            if (category == CxxArmCategory::Xvalue)
                return "static_cast<" + cv + " &&>(" + object + ")";
            return std::string(object);
        };
        const std::string trueExpr = armExpr(trueCategory, trueCall, trueCv, "*p0", truePointer);
        const std::string falseExpr = armExpr(falseCategory, falseCall, falseCv, "*p1", falsePointer);
        const std::string conditional = "true ? " + trueExpr + " : " + falseExpr;
        std::string lastError;
        auto probe = [&](const std::string& tag, const std::string& check) {
            const std::string name = std::format("__cflat_ternary_{}_{:016x}", tag,
                HashWrapperKey(key + "|" + tag));
            const std::string source = "#include <type_traits>\n"
                "extern \"C\" __attribute__((weak)) void " + name + "(" + trueCv + " * p0, "
                + falseCv + " * p1) { " + decls + "using R = decltype(" + conditional + "); "
                + check + " }\n";
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry ignored;
            std::string error;
            const bool accepted = RequestGeneratedCxxWrapper(group, source, name,
                "TERNARY_PROBE", ignored, error);
            if (!accepted) lastError = error;
            return accepted;
        };
        using Kind = CxxTernaryVerdict::Kind;
        if (!probe("valid", ""))
            verdict.kind = lastError.find("ambiguous") != std::string::npos
                ? Kind::Ambiguous : Kind::Ill;
        else if (probe("lref", "static_assert(std::is_lvalue_reference_v<R>, \"\");"))
            verdict.kind = Kind::LvalueRef;
        else if (probe("xref", "static_assert(std::is_rvalue_reference_v<R>, \"\");"))
            verdict.kind = Kind::XvalueRef;
        else
            verdict.kind = Kind::Prvalue;
        if (verdict.kind == Kind::LvalueRef || verdict.kind == Kind::XvalueRef
            || verdict.kind == Kind::Prvalue)
        {
            if (pointerClassPair)
            {
                const std::string& classSpelling = truePointer ? falseSpelling : trueSpelling;
                verdict.resultIsClass = probe("class_result", "static_assert(std::is_same_v<"
                    "std::remove_cvref_t<R>, " + classSpelling + ">, \"\");");
                if (verdict.resultIsClass)
                    verdict.resultIsTrue = !truePointer;
                else
                    verdict.resultIsTrue = probe("true_result", "static_assert(std::is_same_v<"
                        "std::remove_cvref_t<R>, " + trueCv + ">, \"\");");
            }
            else if (nullptrClassPair)
            {
                const bool classIsTrue = !trueNullptr;
                const std::string& classSpelling = classIsTrue ? trueSpelling : falseSpelling;
                verdict.resultIsClass = probe("class_result", "static_assert(std::is_same_v<"
                    "std::remove_cvref_t<R>, " + classSpelling + ">, \"\");");
                verdict.resultIsTrue = verdict.resultIsClass
                    ? classIsTrue
                    : probe("true_result", "static_assert(std::is_same_v<"
                        "std::remove_cvref_t<R>, " + trueCv + ">, \"\");");
            }
            else
            {
                verdict.resultIsClass = true;
                verdict.resultIsTrue = probe("true_result", "static_assert(std::is_same_v<"
                    "std::remove_cvref_t<R>, " + trueCv + ">, \"\");");
            }
        }
        if ((pointerClassPair || nullptrClassPair) && !verdict.resultIsClass)
        {
            const std::string resultName = std::format("__cflat_ternary_result_{:016x}", pairHash);
            const std::string source = "#include <type_traits>\n" + decls
                + "extern \"C\" __attribute__((weak)) auto " + resultName + "(" + trueCv + " * p0, "
                + falseCv + " * p1) -> decltype(" + conditional + ") { return nullptr; }\n";
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry signature;
            std::string error;
            if (RequestGeneratedCxxWrapper(group, source, resultName, "TERNARY_RESULT_TYPE",
                                           signature, error)
                && signature.ret.Pointer && signature.ret.PointerDepth <= 1
                && !signature.ret.ElemPointer)
            {
                verdict.resultType = signature.ret;
                verdict.hasResultType = true;
            }
        }
        cxxTernaryVerdicts_[key] = verdict;
        return verdict;
}

/*
 * `c op= r` on a C++ class lvalue that also has a `T&` conversion: [over.built] adds `T& op= R`
 * through that conversion, so clang ranks it against the written operators. Ask clang instead of
 * ranking by hand: "valid" compiles the expression, "written" reads its result type (the built-in
 * yields exactly T&), "distinct" proves no written candidate also yields T&.
 */
LLVMBackend::CxxCompoundVerdict LLVMBackend::ClassifyCxxClassCompound(const std::string& className,
        const std::string& op, const std::string& rightType, bool rightRvalue,
        const std::string& scalarType, bool rightConst)
{
        CxxCompoundVerdict verdict;
        const std::string key = className + "|" + op + "|" + rightType + (rightConst ? "|c" : "")
            + (rightRvalue ? "|rv|" : "|lv|") + scalarType;
        if (auto known = cxxCompoundVerdicts_.find(key); known != cxxCompoundVerdicts_.end())
            return known->second;
        std::string classSpelling;
        std::string rightSpelling;
        std::string scalarSpelling;
        auto owner = cxxTypeOwnerGroup_.find(className);
        if (owner == cxxTypeOwnerGroup_.end() || !CxxSpellingForCflatType(className, classSpelling)
            || !CxxSpellingForCflatType(rightType, rightSpelling)
            || (!scalarType.empty() && !CxxSpellingForCflatType(scalarType, scalarSpelling)))
            return verdict;
        if (rightConst) rightSpelling = "const " + rightSpelling;
        CxxRequestGroup group = MakeCxxClassRequestGroup(owner->second, className);
        if (group.headers.empty()) return verdict;
        const uint64_t keyHash = HashWrapperKey(key);
        const std::string expr = "(*p0 " + op + (rightRvalue ? " static_cast<" + rightSpelling + " &&>(r))"
                                                             : " r)");
        std::string lastError;
        auto probe = [&](const std::string& tag, const std::string& prefix, const std::string& check) {
            const std::string name = std::format("__cflat_compound_{}_{:016x}", tag, keyHash);
            const std::string source = "#include <type_traits>\n" + prefix
                + "extern \"C\" __attribute__((weak)) void " + name + "(" + classSpelling + " * p0, "
                + rightSpelling + " r) { using R = decltype" + expr + "; " + check
                + " }\n";
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry ignored;
            std::string error;
            const bool accepted = RequestGeneratedCxxWrapper(group, source, name, "COMPOUND_PROBE",
                                                             ignored, error);
            if (!accepted) lastError = error;
            return accepted;
        };
        using Kind = CxxCompoundVerdict::Kind;
        if (!probe("valid", "", ""))
        {
            verdict.kind = lastError.find("ambiguous") != std::string::npos ? Kind::Ambiguous : Kind::Ill;
            verdict.error = lastError.starts_with("clang: ") ? lastError : "clang: " + lastError;
        }
        else if (scalarSpelling.empty()
                 || probe("written", "", "static_assert(!std::is_same_v<R, " + scalarSpelling + " &>, \"\");"))
            verdict.kind = Kind::Written;
        else
        {
            // SFINAE, not requires-expressions: -std=c++17 probes must classify too (clang rejects requires there).
            const std::string tag = std::format("{:016x}", keyHash);
            const std::string helper = "__cflat_compound_distinct_" + tag;
            const std::string freeName = "__cflat_compound_free_" + tag;
            const std::string memberName = "__cflat_compound_member_" + tag;
            const std::string arg = rightRvalue ? "std::declval<R_&&>()" : "std::declval<R_&>()";
            const std::string prefix = "#include <utility>\n"
                "template <class C_, class R_, class T_, class = void> struct " + freeName + " : std::true_type {};\n"
                "template <class C_, class R_, class T_> struct " + freeName + "<C_, R_, T_, std::enable_if_t<"
                "std::is_same_v<decltype(operator" + op + "(std::declval<C_&>(), " + arg + ")), T_&>>> : std::false_type {};\n"
                "template <class C_, class R_, class T_, class = void> struct " + memberName + " : std::true_type {};\n"
                "template <class C_, class R_, class T_> struct " + memberName + "<C_, R_, T_, std::enable_if_t<"
                "std::is_same_v<decltype(std::declval<C_&>().operator" + op + "(" + arg + ")), T_&>>> : std::false_type {};\n"
                "template <class C_, class R_, class T_> constexpr bool " + helper + "() { return " + freeName
                + "<C_, R_, T_>::value && " + memberName + "<C_, R_, T_>::value; }\n";
            verdict.kind = probe("distinct", prefix, "static_assert(" + helper + "<" + classSpelling + ", "
                + rightSpelling + ", " + scalarSpelling + ">(), \"\");") ? Kind::Builtin : Kind::Unknown;
        }
        cxxCompoundVerdicts_[key] = verdict;
        return verdict;
}

/*
 * Lowers one arm of a classified `c ? A : B` to the result type. The wrapper evaluates the real
 * conditional with this arm taken and the other arm in the dead branch of a constant condition, so
 * clang emits exactly the binding, conversion or copy. A reference result hands back the referent's
 * address; a prvalue result is constructed into a new temp. An arm already of the result type is
 * left alone unless it must be copied into a prvalue.
 */
bool LLVMBackend::LowerCxxTernaryArm(NamedVariable& arm, const TypeAndValue& trueArm,
                                     CxxArmCategory trueCategory, const TypeAndValue& falseArm,
                                     CxxArmCategory falseCategory, bool armIsTrue,
                                     const CxxTernaryVerdict& verdict, bool discardResult,
                                     llvm::Value* resultSlot, llvm::Value* callSink,
                                     const std::string& callReturnSpelling,
                                     std::vector<llvm::Value*>* callerOwnedProducerSlots,
                                     bool trackConvertedProducer,
                                     llvm::Value* callSinkEnvironment,
                                     bool callSinkTakesReference)
{
        using Kind = CxxTernaryVerdict::Kind;
        if (callSink != nullptr && callReturnSpelling.empty())
            return false;
        const TypeAndValue& armType = armIsTrue ? trueArm : falseArm;
        const TypeAndValue& otherType = armIsTrue ? falseArm : trueArm;
        const CxxArmCategory armCategory = armIsTrue ? trueCategory : falseCategory;
        const CxxArmCategory otherCategory = armIsTrue ? falseCategory : trueCategory;
        const bool armIsPrvalue = armCategory == CxxArmCategory::Prvalue;
        const bool refResult = verdict.kind == Kind::LvalueRef || verdict.kind == Kind::XvalueRef;
        const std::string armName = ResolveTypeAlias(armType.TypeName);
        const std::string otherName = ResolveTypeAlias(otherType.TypeName);
        const std::string resultName = ResolveTypeAlias(
            verdict.resultIsTrue ? trueArm.TypeName : falseArm.TypeName);
        if (resultSlot == nullptr && callSink == nullptr && armName == resultName
            && (refResult || armIsPrvalue))
            return true;
        if (armType.IsCxxNullptrT && resultSlot != nullptr && !refResult)
        {
            NamedVariable converted = arm;
            std::string refusal;
            const auto ctorResult = ConvertThroughCxxConvertingCtor(
                converted, resultName, resultSlot, refusal);
            if (ctorResult != CxxConvertingCtorResult::Converted)
                return false;
            arm = std::move(converted);
            arm.TypeAndValue = TypeAndValue{ .TypeName = resultName };
            arm.IsRvalue = true;
            arm.BaseType = GetType(TypeAndValue{ .TypeName = resultName });
            return arm.BaseType != nullptr;
        }
        std::string armSpelling;
        std::string otherSpelling;
        std::string resultSpelling;
        if (armType.IsCxxNullptrT) armSpelling = "decltype(nullptr)";
        else if (!CxxSpellingForCflatType(armName, armSpelling)) return false;
        if (otherType.IsCxxNullptrT) otherSpelling = "decltype(nullptr)";
        else if (!CxxSpellingForCflatType(otherName, otherSpelling)) return false;
        if (!CxxSpellingForCflatType(resultName, resultSpelling)) return false;
        auto armOwner = cxxTypeOwnerGroup_.find(armName);
        auto otherOwner = cxxTypeOwnerGroup_.find(otherName);
        auto resultOwner = cxxTypeOwnerGroup_.find(resultName);
        if ((armOwner == cxxTypeOwnerGroup_.end() && !armType.IsCxxNullptrT)
            || (otherOwner == cxxTypeOwnerGroup_.end() && !otherType.IsCxxNullptrT)
            || resultOwner == cxxTypeOwnerGroup_.end())
            return false;
        const std::string armCv = (armType.Pointer
                ? (armType.PointeeConstBit() ? "const " : "") :
                    (CxxTernaryArmConst(armType) ? "const " : ""))
            + armSpelling + (armType.Pointer ? " *" : "");
        const std::string otherCv = (otherType.Pointer
                ? (otherType.PointeeConstBit() ? "const " : "") :
                    (CxxTernaryArmConst(otherType) ? "const " : ""))
            + otherSpelling + (otherType.Pointer ? " *" : "");
        if (resultSlot != nullptr && !refResult && armName != resultName)
        {
            llvm::Value* sourceSlot = arm.Storage;
            NamedVariable converted = arm;
            // TERNARY: an xvalue arm (`move a`) move-constructs a by-value converting-ctor
            // parameter, as clang does; it is never relocated bitwise.
            if (armCategory == CxxArmCategory::Xvalue && converted.Storage != nullptr)
                converted.IsExplicitMove = true;
            std::string refusal;
            const size_t armParamTempMark = pendingOwnedStructTemps.size();
            if (ConvertThroughCxxConvertingCtor(converted, resultName, resultSlot, refusal)
                == CxxConvertingCtorResult::Converted)
            {
                if (armCategory == CxxArmCategory::Lvalue && trackConvertedProducer
                    && callerOwnedProducerSlots != nullptr)
                    for (size_t i = armParamTempMark; i < pendingOwnedStructTemps.size(); ++i)
                    {
                        const auto& temp = pendingOwnedStructTemps[i];
                        if (temp.Alloca == nullptr || ResolveTypeAlias(temp.TypeName) != armName)
                            continue;
                        if (std::find(callerOwnedProducerSlots->begin(),
                                callerOwnedProducerSlots->end(), temp.Alloca)
                            == callerOwnedProducerSlots->end())
                            callerOwnedProducerSlots->push_back(temp.Alloca);
                    }
                if (armIsPrvalue && trackConvertedProducer && sourceSlot != nullptr
                    && callerOwnedProducerSlots != nullptr)
                {
                    std::vector<llvm::AllocaInst*> sourceSlots;
                    std::vector<llvm::PHINode*> sourceJoins;
                    auto collectSourceSlots = [&](auto&& self, llvm::Value* value) -> bool {
                        if (auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(value))
                        {
                            if (std::find(sourceSlots.begin(), sourceSlots.end(), slot)
                                == sourceSlots.end())
                                sourceSlots.push_back(slot);
                            return true;
                        }
                        auto* join = llvm::dyn_cast_or_null<llvm::PHINode>(value);
                        if (join == nullptr || !join->getType()->isPointerTy()) return false;
                        if (std::find(sourceJoins.begin(), sourceJoins.end(), join)
                            != sourceJoins.end())
                            return true;
                        sourceJoins.push_back(join);
                        for (llvm::Value* incoming : join->incoming_values())
                            if (!self(self, incoming)) return false;
                        return true;
                    };
                    if (collectSourceSlots(collectSourceSlots, sourceSlot))
                        for (llvm::AllocaInst* slot : sourceSlots)
                            callerOwnedProducerSlots->push_back(slot);
                    else
                        callerOwnedProducerSlots->push_back(sourceSlot);
                }
                arm = std::move(converted);
                arm.TypeAndValue.TypeName = resultName;
                arm.IsRvalue = true;
                if (callSink == nullptr)
                {
                    arm.BaseType = GetType(TypeAndValue{ .TypeName = resultName });
                    return true;
                }

                const std::string sinkName = std::format("__cflat_ternary_sink_{:016x}",
                    HashWrapperKey(resultSpelling + "|direct|" + armCv + "|"
                        + callReturnSpelling + (callSinkEnvironment != nullptr ? "|env" : "")
                        + (callSinkTakesReference ? "|ref" : "")));
                const std::string sinkArgs = callSinkEnvironment != nullptr
                    ? "void * sink, void * call_env, " : "void * sink, ";
                const std::string callback = "reinterpret_cast<" + callReturnSpelling + " (*) ("
                    + resultSpelling + " &&" + (callSinkEnvironment != nullptr ? ", void *" : "")
                    + ")>(sink)(static_cast<" + resultSpelling + " &&>(*self)"
                    + (callSinkEnvironment != nullptr ? ", call_env" : "") + ")";
                const std::string finish = callReturnSpelling == "void"
                    ? callback + "; guard.value = nullptr; return;"
                    : "auto result = " + callback + "; guard.value = nullptr; return result;";
                const std::string source = "#include <memory>\nextern \"C\" __attribute__((weak)) "
                    + callReturnSpelling + " " + sinkName + "(" + sinkArgs + resultSpelling
                    + " * self) { struct Guard { " + resultSpelling
                    + " * value; ~Guard() { if (value != nullptr) std::destroy_at(value); } }; "
                    + "Guard guard{ self }; " + finish + " }\n";
                CxxRequestGroup group = MakeCxxClassRequestGroup(resultOwner->second, resultName);
                if (group.headers.empty()) return false;
                CxxRequestGroupScope groupScope(*this, &group);
                CSigEntry signature;
                std::string error;
                if (!RequestGeneratedCxxWrapper(group, source, sinkName, "TERNARY_SINK",
                                                 signature, error))
                    return false;
                signature.name = sinkName;
                RegisterCSignatures({ signature }, group.headers.front());
                llvm::Function* function = GetFunction(sinkName);
                if (function == nullptr) return false;
                std::vector<llvm::Value*> wrapperArgs{ callSink };
                if (callSinkEnvironment != nullptr)
                    wrapperArgs.push_back(callSinkEnvironment);
                wrapperArgs.push_back(resultSlot);
                arm.Primary = CreateCallOrInvoke(function->getFunctionType(), function,
                    wrapperArgs, true, callReturnSpelling == "void" ? "" : "cxx.ternary.arg.call");
                arm.Storage = resultSlot;
                arm.BaseType = arm.Primary != nullptr ? arm.Primary->getType() : nullptr;
                return arm.Primary != nullptr;
            }
        }
        /*
         * A prvalue arm converted into a prvalue result keeps guaranteed elision: when its producer
         * is one call returning into the arm's slot (sret), that call moves into a thunk and clang
         * calls the thunk inside the conversion, so the produced object is the converted parameter.
         */
        // Every writer of the arm slot: one per path of a nested `?:` arm, each an sret call or an
        // initializer taking the slot once (a constructor expression) with its result unused.
        struct Producer { llvm::CallBase* call; unsigned slotArg; bool sret; };
        std::vector<Producer> producers;
        // A nested arm whose paths built into different slots joins them with a storage PHI.
        // Deeper nesting joins those PHIs again; every leaf slot is collected through them.
        std::vector<llvm::AllocaInst*> producerSlots;
        std::vector<llvm::PHINode*> storageJoins;
        auto collectSlots = [&](auto&& self, llvm::Value* value) -> bool {
            if (auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(value))
            {
                if (std::find(producerSlots.begin(), producerSlots.end(), slot) == producerSlots.end())
                    producerSlots.push_back(slot);
                return true;
            }
            auto* join = llvm::dyn_cast_or_null<llvm::PHINode>(value);
            if (join == nullptr || !join->getType()->isPointerTy()) return false;
            if (std::find(storageJoins.begin(), storageJoins.end(), join) != storageJoins.end())
                return true;
            storageJoins.push_back(join);
            for (llvm::Value* incoming : join->incoming_values())
                if (!self(self, incoming)) return false;
            return true;
        };
        if (!collectSlots(collectSlots, arm.Storage)) producerSlots.clear();
        if (trackConvertedProducer)
            if (auto* direct = llvm::dyn_cast_or_null<llvm::AllocaInst>(arm.Storage);
                direct != nullptr
                && std::find(producerSlots.begin(), producerSlots.end(), direct) == producerSlots.end())
                producerSlots.push_back(direct);
        auto isStorageJoin = [&](llvm::User* user) {
            return std::find(storageJoins.begin(), storageJoins.end(), user) != storageJoins.end();
        };
        if (armIsPrvalue && !refResult)
            for (llvm::AllocaInst* slot : producerSlots)
            {
                bool clean = true;
                for (llvm::User* user : slot->users())
                {
                    if (llvm::isa<llvm::LoadInst>(user) || isStorageJoin(user)) continue;
                    // A nested arm's join zero-fills the shared slot before either path runs.
                    if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        store != nullptr && store->getPointerOperand() == slot
                        && llvm::isa<llvm::Constant>(store->getValueOperand()))
                        continue;
                    auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                    if (call == nullptr || call->getFunction() != builder->GetInsertBlock()->getParent())
                    {
                        clean = false;
                        break;
                    }
                    if (call->isLifetimeStartOrEnd()) continue;
                    unsigned uses = 0;
                    for (unsigned n = 0; n < call->arg_size(); ++n)
                    {
                        if (call->getArgOperand(n) != slot) continue;
                        const bool sret = call->paramHasAttr(n, llvm::Attribute::StructRet);
                        if (++uses > 1 || (!sret && !call->use_empty())) clean = false;
                        else producers.push_back({ call, n, sret });
                    }
                    if (uses == 0) clean = false;
                }
                if (!clean)
                {
                    producers.clear();
                    break;
                }
            }
        bool needsReturnProbe = false;
        for (const Producer& producer : producers) needsReturnProbe |= !producer.sret;
        // An initializer producer becomes `A f(void *)`; only valid when clang returns A indirectly.
        if (needsReturnProbe)
        {
            const std::string probeName = std::format("__cflat_ternary_retabi_{:016x}",
                HashWrapperKey(armCv + "|ternary-return-abi"));
            const std::string probeSource = "extern \"C\" __attribute__((weak)) " + armCv + " "
                + probeName + "(void * p0) { return reinterpret_cast<" + armCv
                + " (*)(void *)>(p0)(nullptr); }\n";
            CxxRequestGroup probeGroup = MakeCxxClassRequestGroup(armOwner->second, armName);
            CSigEntry probeSignature;
            std::string probeError;
            bool indirect = false;
            if (!probeGroup.headers.empty())
            {
                CxxRequestGroupScope probeScope(*this, &probeGroup);
                indirect = RequestGeneratedCxxWrapper(probeGroup, probeSource, probeName,
                        "TERNARY_RETURN_ABI", probeSignature, probeError)
                    && probeSignature.abi.valid
                    && probeSignature.abi.ret.kind == cflat_cinterop::RawAbiSlot::Indirect
                    && !probeSignature.abi.ret.sretAfterThis;
            }
            if (!indirect) producers.clear();
        }
        // MS sink wrapper (no result slot, callee-destroyed B): re-call the producer in the
        // wrapper so A is elided into B's parameter; a caller-owned A would be moved (extra move).
        const bool callerOwnedProducer = trackConvertedProducer && !producerSlots.empty()
            && (resultSlot != nullptr
                || (callSink != nullptr && !IsCxxParamDestroyedInCallee(resultName)))
            && armIsPrvalue && !refResult && armName != resultName;
        if (callerOwnedProducer && callerOwnedProducerSlots != nullptr)
            for (llvm::AllocaInst* slot : producerSlots)
                callerOwnedProducerSlots->push_back(slot);
        // A discarded result is the whole full-expression in clang: temporaries die in its order.
        const bool thunkArm = !producers.empty() && !callerOwnedProducer;
        const bool discardInClang = thunkArm && discardResult;
        // The never-taken arm is a null dereference: a constant condition never evaluates it.
        // Lvalue arms stay lvalues; xvalue and (modelled) prvalue arms are rvalue-reference casts.
        const std::string taken = thunkArm
            ? "reinterpret_cast<" + armCv + " (*)(void *)>(p0)(p1)"
            : armCategory != CxxArmCategory::Lvalue
            ? "static_cast<" + armCv + " &&>(*p0)" : std::string("*p0");
        const std::string other = otherCategory != CxxArmCategory::Lvalue
            ? "static_cast<" + otherCv + " &&>(*(" + otherCv + " *)nullptr)"
            : "*(" + otherCv + " *)nullptr";
        const std::string conditional = std::string("(") + (armIsTrue ? "true" : "false") + " ? "
            + (armIsTrue ? taken : other) + " : " + (armIsTrue ? other : taken) + ")";
        const std::string wrapperKey = resultSpelling + "|" + armCv + "|" + otherCv + "|"
            + (armIsTrue ? "t" : "f") + CxxArmCategoryTag(armCategory) + "|"
            + CxxArmCategoryTag(otherCategory)
            + (refResult ? "r" : "v") + (thunkArm ? "k" : "") + (discardInClang ? "d" : "")
            + (callSink != nullptr ? "|call|" + callReturnSpelling
                + (callSinkEnvironment != nullptr ? "|env" : "")
                + (callSinkTakesReference ? "|ref" : "")
                + (resultSlot != nullptr ? "|out" : "") : std::string())
            + "|" + conditional;
        const std::string wrapperName = std::format("__cflat_ternary_arm_{:016x}",
            HashWrapperKey(wrapperKey));
        const std::string prologue = "#include <memory>\n#include <new>\n#include <type_traits>\n"
            "extern \"C\" __attribute__((weak)) ";
        const std::string armParams = thunkArm ? std::string("void * p0, void * p1")
                                               : armCv + " * p0";
        std::string source;
        const bool callSinkHasEnvironment = callSink != nullptr && callSinkEnvironment != nullptr;
        const std::string sinkParams = callSinkHasEnvironment
            ? "void * sink, void * call_env, " : "void * sink, ";
        const std::string sinkEnvironmentArg = callSinkHasEnvironment ? ", call_env" : "";
        // A sink taking a reference never destroys B: the wrapper's temporary does, after the call.
        if (callSink != nullptr && resultSlot == nullptr && !callSinkTakesReference
            && IsCxxParamDestroyedInCallee(resultName))
        {
            // MS ABI: callee destroys the by-value parameter; B lives in caller-owned storage.
            // One full-expression keeps the converted-from arm alive through the call.
            const std::string callback = "reinterpret_cast<" + callReturnSpelling + " (*)("
                + resultSpelling + " &&" + (callSinkHasEnvironment ? ", void *" : std::string())
                + ")>(sink)(static_cast<" + resultSpelling + " &&>(*new (storage) "
                + resultSpelling + "(" + conditional + "))" + sinkEnvironmentArg + ")";
            source = prologue + callReturnSpelling + " " + wrapperName + "(" + sinkParams
                + armParams + ") { alignas(" + resultSpelling + ") unsigned char storage[sizeof("
                + resultSpelling + ")]; return " + callback + "; }\n";
        }
        else if (callSink != nullptr && resultSlot != nullptr)
        {
            const std::string callback = "reinterpret_cast<" + callReturnSpelling + " (*) ("
                + resultSpelling + " &&" + (callSinkHasEnvironment ? ", void *" : std::string())
                + ")>(sink)(static_cast<" + resultSpelling + " &&>(*self)"
                + sinkEnvironmentArg + ")";
            const std::string finish = callReturnSpelling == "void"
                ? callback + "; guard.value = nullptr; return;"
                : "auto result = " + callback + "; guard.value = nullptr; return result;";
            source = prologue + callReturnSpelling + " " + wrapperName + "(" + sinkParams
                + resultSpelling + " * self, " + armParams + ") { ::new (static_cast<void *>(self)) "
                + resultSpelling + "(" + conditional + "); struct Guard { " + resultSpelling
                + " * value; ~Guard() { if (value != nullptr) std::destroy_at(value); } }; "
                + "Guard guard{ self }; " + finish + " }\n";
        }
        else if (callSink != nullptr)
        {
            const std::string callback = "reinterpret_cast<" + callReturnSpelling + " (*)("
                + resultSpelling + " &&" + (callSinkHasEnvironment ? ", void *" : std::string())
                + ")>(sink)(" + conditional + sinkEnvironmentArg + ")";
            source = prologue + callReturnSpelling + " " + wrapperName + "(" + sinkParams
                + armParams + ") { return " + callback + "; }\n";
        }
        else if (refResult && resultSlot == nullptr)
            source = prologue + resultSpelling + " * " + wrapperName + "(" + armCv + " * p0) { "
                "static_assert(std::is_reference_v<decltype(" + conditional + ")>, \"\"); "
                "auto &&r = " + conditional + "; return const_cast<" + resultSpelling
                + " *>(&r); }\n";
        else if (discardInClang)
            source = prologue + "void " + wrapperName + "(" + armParams + ") { (void)"
                + conditional + "; }\n";
        else
            source = prologue + "void " + wrapperName + "(" + resultSpelling + " * self, "
                + armParams + ") { ::new (static_cast<void *>(self)) " + resultSpelling + "("
                + conditional + "); }\n";
        CxxRequestGroup group = MakeCxxClassRequestGroup(resultOwner->second, resultName,
            CxxTypeOwnerGroupsOf({ armName, otherName }));
        if (group.headers.empty()) return false;
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "TERNARY_ARM",
                                        signature, error))
            return false;
        signature.name = wrapperName;
        RegisterCSignatures({ signature }, group.headers.front());
        llvm::Function* function = GetFunction(wrapperName);
        if (function == nullptr) return false;
        llvm::Type* resultObject = GetType(TypeAndValue{ .TypeName = resultName });
        if (thunkArm)
        {
            /*
             * Each producer's other operands (and an indirect callee) are stored into the env at the
             * producer's own position, with a path selector when there are several; the thunk
             * rebuilds the selected call with its sret parameter as the destination.
             */
            const bool selected = producers.size() > 1;
            std::vector<llvm::Type*> fieldTypes;
            if (selected) fieldTypes.push_back(builder->getInt32Ty());
            struct Captured { std::vector<llvm::Value*> values; unsigned first; bool direct; };
            std::vector<Captured> captures;
            for (const Producer& producer : producers)
            {
                Captured captured{ {}, static_cast<unsigned>(fieldTypes.size()),
                                   llvm::isa<llvm::Function>(producer.call->getCalledOperand()) };
                for (unsigned n = 0; n < producer.call->arg_size(); ++n)
                    if (n != producer.slotArg) captured.values.push_back(producer.call->getArgOperand(n));
                if (!captured.direct) captured.values.push_back(producer.call->getCalledOperand());
                for (llvm::Value* value : captured.values) fieldTypes.push_back(value->getType());
                captures.push_back(std::move(captured));
            }
            auto* envType = llvm::StructType::get(*context, fieldTypes);
            llvm::Value* env = llvm::ConstantPointerNull::get(builder->getPtrTy());
            if (!fieldTypes.empty())
            {
                env = AllocaAtEntry(envType, nullptr, "cxx.ternary.env");
                for (size_t p = 0; p < producers.size(); ++p)
                {
                    llvm::IRBuilder<> at(producers[p].call);
                    if (selected)
                        at.CreateStore(at.getInt32(static_cast<uint32_t>(p)),
                                       at.CreateStructGEP(envType, env, 0));
                    for (unsigned n = 0; n < captures[p].values.size(); ++n)
                        at.CreateStore(captures[p].values[n],
                                       at.CreateStructGEP(envType, env, captures[p].first + n));
                }
            }
            auto* thunkType = llvm::FunctionType::get(builder->getVoidTy(),
                { builder->getPtrTy(), builder->getPtrTy() }, false);
            auto* thunk = llvm::Function::Create(thunkType, llvm::GlobalValue::InternalLinkage,
                "__cflat_ternary_thunk", module.get());
            if (llvm::Type* armObject = GetType(TypeAndValue{ .TypeName = armName }))
            {
                thunk->addParamAttr(0, llvm::Attribute::getWithStructRetType(*context, armObject));
                thunk->addParamAttr(0, llvm::Attribute::NoAlias);
            }
            auto* entry = llvm::BasicBlock::Create(*context, "entry", thunk);
            auto* done = llvm::BasicBlock::Create(*context, "done", thunk);
            llvm::IRBuilder<>(done).CreateRetVoid();
            llvm::IRBuilder<> head(entry);
            llvm::SwitchInst* select = nullptr;
            if (selected)
                select = head.CreateSwitch(head.CreateLoad(head.getInt32Ty(),
                    head.CreateStructGEP(envType, thunk->getArg(1), 0)), done,
                    static_cast<unsigned>(producers.size()));
            for (size_t p = 0; p < producers.size(); ++p)
            {
                llvm::CallBase* original = producers[p].call;
                auto* block = selected ? llvm::BasicBlock::Create(*context, "path", thunk) : entry;
                if (selected) select->addCase(head.getInt32(static_cast<uint32_t>(p)), block);
                llvm::IRBuilder<> body(block);
                std::vector<llvm::Value*> loaded;
                loaded.reserve(loaded.size() + captures[p].values.size());
                for (unsigned n = 0; n < captures[p].values.size(); ++n)
                    loaded.push_back(body.CreateLoad(fieldTypes[captures[p].first + n],
                        body.CreateStructGEP(envType, thunk->getArg(1), captures[p].first + n)));
                std::vector<llvm::Value*> args;
                for (unsigned n = 0, next = 0; n < original->arg_size(); ++n)
                    args.push_back(n == producers[p].slotArg ? thunk->getArg(0) : loaded[next++]);
                llvm::CallInst* rebuilt = body.CreateCall(original->getFunctionType(),
                    captures[p].direct ? original->getCalledOperand() : loaded.back(), args);
                rebuilt->setAttributes(original->getAttributes());
                rebuilt->setCallingConv(original->getCallingConv());
                body.CreateBr(done);
            }
            // The produced object now lives and dies in clang's conversion, not in the arm's slot.
            for (llvm::AllocaInst* slot : producerSlots) ReleaseOwnedStructTempInPlace(slot);
            for (const Producer& producer : producers)
            {
                // An invoke leaves its block by its normal edge; the call now runs in the thunk.
                if (auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(producer.call))
                {
                    invoke->getUnwindDest()->removePredecessor(invoke->getParent());
                    llvm::BranchInst::Create(invoke->getNormalDest(), invoke->getIterator());
                }
                producer.call->eraseFromParent();
            }
            // The wrapper (and the producer it now runs) may throw: unwind through this frame's cleanups.
            if (discardInClang)
            {
                CreateCallOrInvoke(function->getFunctionType(), function, { thunk, env }, true);
                llvm::Value* slot = AllocaAtEntry(resultObject, nullptr, "cxx.ternary.discard");
                arm.Storage = slot;
                arm.Primary = llvm::Constant::getNullValue(resultObject);
            }
            else
            {
                if (callSink != nullptr)
                {
                    std::vector<llvm::Value*> wrapperArgs{ callSink };
                    if (callSinkHasEnvironment) wrapperArgs.push_back(callSinkEnvironment);
                    if (resultSlot != nullptr) wrapperArgs.push_back(resultSlot);
                    wrapperArgs.push_back(thunk);
                    wrapperArgs.push_back(env);
                    arm.Primary = CreateCallOrInvoke(function->getFunctionType(), function,
                        wrapperArgs, true, callReturnSpelling == "void" ? "" : "cxx.ternary.arg.call");
                    arm.Storage = resultSlot;
                    arm.BaseType = arm.Primary != nullptr ? arm.Primary->getType() : nullptr;
                    return arm.Primary != nullptr;
                }
                llvm::Value* slot = resultSlot != nullptr ? resultSlot : CreateAlloca(resultObject);
                CreateCallOrInvoke(function->getFunctionType(), function, { slot, thunk, env }, true);
                if (resultSlot == nullptr && IsForeignNontrivialCxxClass(resultName))
                    RegisterOwnedStructTemp(slot, resultName);
                arm.Storage = slot;
                arm.Primary = CreateLoad(resultObject, slot);
            }
        }
        else
        {
            llvm::Value* storage = arm.Storage;
            if (storage == nullptr)
            {
                llvm::Type* valueType = arm.BaseType != nullptr ? arm.BaseType : GetType(armType);
                if (valueType == nullptr || !valueType->isSized()) return false;
                storage = AllocaAtEntry(valueType, nullptr, "cxx.ternary.arm");
                llvm::Value* value = arm.Primary != nullptr ? arm.Primary : LoadArgStorage(arm);
                if (value == nullptr) return false;
                builder->CreateStore(value, storage);
            }
            if (callSink != nullptr)
            {
                std::vector<llvm::Value*> wrapperArgs{ callSink };
                if (callSinkHasEnvironment) wrapperArgs.push_back(callSinkEnvironment);
                if (resultSlot != nullptr) wrapperArgs.push_back(resultSlot);
                wrapperArgs.push_back(storage);
                arm.Primary = CreateCallOrInvoke(function->getFunctionType(), function,
                    wrapperArgs, true, callReturnSpelling == "void" ? "" : "cxx.ternary.arg.call");
                arm.Storage = resultSlot;
                arm.BaseType = arm.Primary != nullptr ? arm.Primary->getType() : nullptr;
                return arm.Primary != nullptr;
            }
            if (refResult && resultSlot == nullptr)
            {
                llvm::Value* pointer = CreateCallOrInvoke(function->getFunctionType(), function,
                    { storage }, true, "cxx.ternary.ref");
                arm.Storage = pointer;
                arm.Primary = CreateLoad(resultObject, pointer);
            }
            else
            {
                llvm::Value* slot = resultSlot != nullptr ? resultSlot : CreateAlloca(resultObject);
                CreateCallOrInvoke(function->getFunctionType(), function, { slot, storage }, true);
                if (resultSlot == nullptr && IsForeignNontrivialCxxClass(resultName))
                    RegisterOwnedStructTemp(slot, resultName);
                arm.Storage = slot;
                arm.Primary = CreateLoad(resultObject, slot);
        }
        }
        arm.BaseType = resultObject;
        arm.TypeAndValue = TypeAndValue{};
        arm.TypeAndValue.TypeName = resultName;
        arm.IsRvalue = resultSlot != nullptr || !refResult;
        return true;
}

/*
 * Whether a `sourceType` xvalue implicitly converts to `[const] pointeeType *`, decided by clang:
 * a wrapper returning the xvalue from a pointer-returning function is copy-initialization, i.e.
 * std::is_convertible<S&&, P*>. Inherited, templated and derived-pointer conversion operators
 * (plus the trailing standard conversion) are all clang's lookup; any rejection means "no".
 */
bool LLVMBackend::HasImplicitClassPointerConversion(const std::string& sourceType,
                                                    const std::string& pointeeType,
                                                    bool pointeeConst)
{
        const std::string key = sourceType + "|" + pointeeType + (pointeeConst ? "|const" : "|");
        if (auto known = cxxXvaluePointerConversions_.find(key);
            known != cxxXvaluePointerConversions_.end())
            return known->second;
        bool& answer = cxxXvaluePointerConversions_[key];
        answer = false;
        std::string sourceSpelling;
        std::string pointeeSpelling;
        if (!IsCxxRecord(sourceType) || !CxxSpellingForCflatType(sourceType, sourceSpelling)
            || !CxxSpellingForCflatType(pointeeType, pointeeSpelling))
            return false;
        auto groupIt = cxxTypeOwnerGroup_.find(sourceType);
        if (groupIt == cxxTypeOwnerGroup_.end()) return false;
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, sourceType);
        if (group.headers.empty()) return false;
        const std::string target = (pointeeConst ? "const " : "") + pointeeSpelling + " *";
        const std::string wrapperName = std::format("__cflat_xvptr_{:016x}",
            HashWrapperKey(key + "|xvalue-pointer-conversion|" + sourceSpelling + "|" + target));
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) " + target + " "
            + wrapperName + "(" + sourceSpelling + " * p0) { return static_cast<" + sourceSpelling
            + " &&>(*p0); }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        answer = RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                            "XVALUE_POINTER_CONVERSION", signature, error);
        return answer;
}

llvm::Value* LLVMBackend::ConvertCxxXvalueToPointer(const NamedVariable& source,
                                                     const TypeAndValue& pointerType)
{
        const std::string sourceType = source.TypeAndValue.TypeName;
        if (source.TypeAndValue.Pointer || !IsCxxRecord(sourceType)
            || !pointerType.Pointer || pointerType.TypeName.empty())
            return nullptr;
        std::string sourceSpelling;
        std::string pointeeSpelling;
        if (!CxxSpellingForCflatType(sourceType, sourceSpelling)
            || !CxxSpellingForCflatType(pointerType.TypeName, pointeeSpelling))
            return nullptr;
        const bool pointeeConst = pointerType.PointeeConstBit();
        const std::string key = sourceType + "|" + pointerType.TypeName
            + (pointeeConst ? "|const" : "|");
        auto owner = cxxTypeOwnerGroup_.find(sourceType);
        if (owner == cxxTypeOwnerGroup_.end()) return nullptr;
        CxxRequestGroup group = MakeCxxClassRequestGroup(owner->second, sourceType);
        if (group.headers.empty()) return nullptr;
        const std::string target = (pointeeConst ? "const " : "") + pointeeSpelling + " *";
        const std::string wrapperName = std::format("__cflat_xvptr_{:016x}",
            HashWrapperKey(key + "|xvalue-pointer-conversion|" + sourceSpelling + "|" + target));
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) " + target + " "
            + wrapperName + "(" + sourceSpelling + " * p0) { return static_cast<" + sourceSpelling
            + " &&>(*p0); }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                        "XVALUE_POINTER_CONVERSION", signature, error))
            return nullptr;
        signature.name = wrapperName;
        RegisterCSignatures({ signature }, group.headers.front());
        llvm::Function* function = GetFunction(wrapperName);
        if (function == nullptr) return nullptr;
        llvm::Value* storage = source.Storage;
        if (storage == nullptr)
        {
            llvm::Type* valueType = source.BaseType != nullptr
                ? source.BaseType : GetType(source.TypeAndValue);
            if (valueType == nullptr || !valueType->isSized()) return nullptr;
            storage = AllocaAtEntry(valueType, nullptr, "cxx.xvalue.pointer");
            llvm::Value* value = source.Primary != nullptr ? source.Primary : LoadArgStorage(source);
            if (value == nullptr) return nullptr;
            builder->CreateStore(value, storage);
        }
        return builder->CreateCall(function, { storage }, "cxx.xvalue.pointer.result");
}

bool LLVMBackend::CxxCopyInitNeedsClangWrapper(const NamedVariable& source,
                                                const std::string& targetType)
{
        if (source.TypeAndValue.Pointer) return false;
        const TypeAndValue argType = InferImplicitCxxArgumentType(source, *this);
        if (!argType.Pointer && IsCxxRecord(argType.TypeName) && IsCxxRecord(targetType)
            && ResolveTypeAlias(argType.TypeName) != ResolveTypeAlias(targetType)
            && IsCxxDerivedToBaseValue(argType, TypeAndValue{ .TypeName = targetType }, nullptr))
            return true;
        if (!IsCxxRecord(targetType)) return false;
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(targetType);
        if (info == nullptr) return false;
        NamedVariable probe = source;
        probe.TypeAndValue = argType;
        probe.TypeAndValue.VariableName.clear();
        for (const CxxClassInfo::Structor& ctor : info->constructors)
        {
            if (ctor.isExplicit || ctor.isDeleted || ctor.isCopyCtor || ctor.isMoveCtor
                || ctor.isDefaultCtor || ctor.params.size() < 3
                || ctor.defaultArgs.size() != ctor.params.size())
                continue;
            bool defaultsPresent = true;
            bool nonconstantDefault = false;
            for (size_t i = 2; i < ctor.params.size(); ++i)
            {
                const auto& def = ctor.defaultArgs[i];
                defaultsPresent = defaultsPresent && !def.kind.empty();
                const bool scalarExpression = def.kind != "int" && def.kind != "enum"
                    && def.kind != "bool" && def.kind != "float" && def.kind != "double"
                    && def.kind != "nullptr";
                nonconstantDefault = nonconstantDefault
                    || (scalarExpression && !ctor.params[i].Pointer
                        && !IsForeignNontrivialCxxClass(ctor.params[i].TypeName));
            }
            // A class default built in place needs no wrapper; one passed in registers (MS x64) does.
            if (!nonconstantDefault && defaultsPresent
                && !CxxCtorDefaultsDirect(targetType, ctor, 2))
                for (size_t i = 2; i < ctor.params.size(); ++i)
                    nonconstantDefault = nonconstantDefault
                        || (ctor.defaultArgs[i].kind == "nonconst" && !ctor.params[i].Pointer
                            && IsForeignNontrivialCxxClass(ctor.params[i].TypeName));
            const bool exactFirstParameter = ResolveTypeAlias(argType.TypeName)
                == ResolveTypeAlias(ctor.params[1].TypeName);
            const auto isArithmeticOrUnscopedEnum = [&](const TypeAndValue& type) {
                if (type.Pointer || type.IsScopedEnum || IsCxxRecord(type.TypeName)) return false;
                const llvm::Type* llvmType = GetType(type);
                return llvmType != nullptr
                    && (llvmType->isIntegerTy() || llvmType->isFloatingPointTy());
            };
            // Floating -> integer stays refused (it loses the fraction), as on the literal-default path.
            const bool implicitArithmeticConversion =
                isArithmeticOrUnscopedEnum(argType)
                && isArithmeticOrUnscopedEnum(ctor.params[1])
                && !(GetType(argType)->isFloatingPointTy()
                     && GetType(ctor.params[1])->isIntegerTy()
                     && !GetType(ctor.params[1])->isIntegerTy(1));
            if (defaultsPresent && nonconstantDefault
                && (exactFirstParameter || implicitArithmeticConversion
                    || ClassifyCxxImplicitArgument(probe, ctor.params[1],
                        /*cxxByValueParam*/ true,
                        /*allowTemplateClassConversion*/ false,
                        /*allowScalarNarrowing*/ true) == CxxArgConversion::Convertible))
                return true;
        }
        return false;
}

const LLVMBackend::FunctionSymbol* LLVMBackend::CxxCtorOverloadedNameArgument(
        const std::string& typeName, const NamedVariable& arg, size_t index, size_t argCount,
        std::string& refusal)
{
        refusal.clear();
        if (arg.CallerName.empty() || arg.Storage != nullptr || !IsNamedFunctionValue(arg))
            return nullptr;
        auto overloads = functionTable.find(ResolveQualifiedName(arg.CallerName));
        if (overloads == functionTable.end()) return nullptr;
        std::vector<const FunctionSymbol*> distinct;
        for (const auto& sym : overloads->second)
            if (!sym.IsMethod && sym.Function != nullptr
                && std::none_of(distinct.begin(), distinct.end(),
                       [&](const FunctionSymbol* prior) { return prior->Function == sym.Function; }))
                distinct.push_back(&sym);
        if (distinct.size() < 2) return nullptr;
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr) return nullptr;
        // Every overload some same-arity constructor's function-pointer parameter binds.
        std::vector<const FunctionSymbol*> bound;
        bool anyCandidate = false;
        for (const auto& ctor : info->constructors)
        {
            if (ctor.params.size() != argCount + 1) continue;
            anyCandidate = true;
            const TypeAndValue& param = ctor.params[index + 1];
            if (!param.IsFunctionPointer) continue;
            for (const FunctionSymbol* sym : distinct)
            {
                const TypeAndValue sig = FuncPtrSigOfSymbol(*sym);
                if ((!FuncPtrSignaturesProvablyDiffer(AliasAlignedCallbackSig(sig, param), param)
                        || FuncPtrFewerParamsCanAdapt(sig, param))
                    && std::find(bound.begin(), bound.end(), sym) == bound.end())
                    bound.push_back(sym);
            }
        }
        if (!anyCandidate) return nullptr;
        if (bound.size() == 1) return bound.front();
        refusal = std::format("address of overloaded function '{}' does not match required type '{}'",
            arg.CallerName, DisplayCxxClassName(typeName));
        return nullptr;
}

LLVMBackend::CxxConvertingCtorResult LLVMBackend::ConvertThroughCxxConvertingCtor(
        NamedVariable& source, const std::string& targetType, llvm::Value* intoSlot,
        std::string& refusal, bool directInit, bool allowScalarNarrowing)
{
        refusal.clear();
        if (source.Primary == nullptr && source.Storage != nullptr
            && (source.TypeAndValue.Pointer || source.TypeAndValue.TypeName != targetType))
            source.Primary = LoadArgStorage(source);
        if (source.Primary == nullptr) return CxxConvertingCtorResult::NotApplicable;
        // A `?:` whose arms both point at one C++ record carries that pointee only in its join.
        if (source.TypeAndValue.TypeName.empty() && !source.TypeAndValue.Pointer
            && source.Primary->getType()->isPointerTy() && source.JoinClassPointeeDepth == 1
            && IsCxxRecord(source.JoinClassPointee) && IsCxxRecord(targetType))
        {
            source.TypeAndValue.TypeName = source.JoinClassPointee;
            source.TypeAndValue.Pointer = true;
            source.TypeAndValue.PointerDepth = 1;
        }
        // A literal reaches here with only its value; type it the way a call argument is typed.
        if (source.BaseType == nullptr) source.BaseType = source.Primary->getType();
        if (IsCxxRecord(targetType))
            if (const std::string cvError = CxxCtorConstScalarReferenceError(
                    targetType, { source }, directInit);
                !cvError.empty())
            {
                refusal = cvError;
                return CxxConvertingCtorResult::Refused;
            }
        if (IsCxxRecord(targetType)
            && (!source.LiteralIdentity.empty() || source.IsCxxMacroGlobal))
            RejectLiteralZeroCxxConstructorFunctionSlotArgs(
                targetType, { source }, { source.Primary });
        // Direct-initialization (`T(x)`, a cast): explicit constructors are candidates and clang
        // ranks them, so the wrapper is spelled as the constructor call (literals as const char*).
        if (directInit)
        {
            if (!IsCxxRecord(targetType))
                return CxxConvertingCtorResult::NotApplicable;
            // A function designator `(R)(fn)` is its thin pointer `R (*)(A)`, as a function<> value;
            // an overloaded name takes the one overload the constructors' parameters select.
            if (source.TypeAndValue.TypeName.empty() && IsCxxFunctionDesignatorArgument(source))
            {
                const FunctionSymbol* symbol =
                    CxxCtorOverloadedNameArgument(targetType, source, 0, 1, refusal);
                if (!refusal.empty()) return CxxConvertingCtorResult::Refused;
                if (symbol != nullptr) source.Primary = symbol->Function;
                else symbol = FindSymbolForFunction(
                    llvm::cast<llvm::Function>(source.Primary->stripPointerCasts()));
                if (symbol != nullptr)
                {
                    const TypeAndValue signature = FuncPtrSigOfSymbol(*symbol);
                    source.Primary = BareFunctionToThinValue(source.Primary, &signature);
                    source.BaseType = source.Primary->getType();
                    source.TypeAndValue = signature;
                }
            }
            NamedVariable probe = source;
            // Only a literal is const char*; a mutable char* rvalue keeps its spelling.
            if (!source.IsStringLiteral) probe.IsRvalue = false;
            probe.IsTopLevelConst = CxxConstReceiverKind(source) != 0;
            // Keep array shape here so clang can bind array references before applying decay.
            if (!IsCxxFixedArrayArgument(source))
                probe.TypeAndValue = InferImplicitCxxArgumentType(source, *this);
            probe.TypeAndValue.VariableName.clear();
            std::string wrapperName;
            std::string wrapperError;
            if (!RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                               /*copyInit*/ false))
            {
                refusal = wrapperError;
                return refusal.empty() ? CxxConvertingCtorResult::NotApplicable
                                       : CxxConvertingCtorResult::Refused;
            }
            ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
            return CxxConvertingCtorResult::Converted;
        }
        // A copy-initialized slot is the by-value parameter shape of the call-argument position.
        // When the source has an implicit conversion operator, let clang resolve the whole
        // copy-initialization sequence before the listed constructor fast path can choose one.
        const TypeAndValue argType = InferImplicitCxxArgumentType(source, *this);
        if (CxxCopyInitNeedsClangWrapper(source, targetType))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                              /*copyInit*/ true))
            {
                ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                return CxxConvertingCtorResult::Converted;
            }
            if (!wrapperError.empty())
            {
                refusal = wrapperError;
                return CxxConvertingCtorResult::Refused;
            }
        }
        const std::vector<NamedVariable> scalarSource{ source };
        if (!argType.Pointer && IsCxxRecord(targetType)
            && CxxUnnamedEnumExpression(source.Storage) != nullptr
            && HasHiddenScalarCxxConstructor(targetType, { argType }, &scalarSource))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            probe.IsRvalue = true;
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                              /*copyInit*/ true))
            {
                ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                return CxxConvertingCtorResult::Converted;
            }
            refusal = wrapperError;
            return refusal.empty() ? CxxConvertingCtorResult::NotApplicable
                                   : CxxConvertingCtorResult::Refused;
        }
        if (!argType.Pointer && IsCxxRecord(argType.TypeName) && IsCxxRecord(targetType)
            && ResolveTypeAlias(argType.TypeName) != ResolveTypeAlias(targetType))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            std::string why;
            std::vector<NamedVariable> arguments{ probe };
            if (SelectCxxConstructorListed(targetType, { argType }, why,
                    /*allowNumericConversions*/ true, &arguments,
                    /*allowExplicit*/ false, allowScalarNarrowing) == nullptr
                && (why == "const class object cannot bind a non-const class reference"
                    || why.find("non-const lvalue reference") != std::string::npos
                    || (CxxConstReceiverKind(probe) != 0
                        && [&]() {
                            const CxxClassInfo* info = GetCxxClassInfo(targetType);
                            if (info == nullptr) return false;
                            return std::any_of(info->constructors.begin(), info->constructors.end(),
                                [](const CxxClassInfo::Structor& candidate) {
                                    return candidate.params.size() > 1
                                        && candidate.params[1].Pointer
                                        && candidate.params[1].IsAlias
                                        && !candidate.params[1].CxxConstRef();
                                });
                        }())))
            {
                std::string wrapperName;
                std::string wrapperError;
                if (!RequestCxxVariadicConstructor(targetType, { probe }, wrapperName,
                                                   wrapperError, /*copyInit*/ true))
                {
                    refusal = wrapperError;
                    // No wrapper text: relay clang's own copy-initialization refusal (lazy, cached).
                    if (refusal.empty())
                        if (std::string clangText = CxxCopyInitRefusal(probe, targetType);
                            !clangText.empty())
                            refusal = "clang: " + clangText;
                    return refusal.empty() ? CxxConvertingCtorResult::NotApplicable
                                           : CxxConvertingCtorResult::Refused;
                }
            }
        }
        // A deleted converting constructor (`Src&&`, `const Src&&`, a template) may win the pick for
        // this source: clang's copy-initialization decides, not CFlat's ranking.
        if (!source.TypeAndValue.Pointer && IsCxxRecord(argType.TypeName)
            && argType.TypeName != targetType && IsCxxRecord(targetType)
            && HasDeletedConvertingCtor(targetType))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            probe.IsRvalue = true;
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                              /*copyInit*/ true))
            {
                ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                return CxxConvertingCtorResult::Converted;
            }
            refusal = wrapperError;
            return CxxConvertingCtorResult::Refused;
        }
        if (!source.TypeAndValue.Pointer && IsCxxRecord(argType.TypeName)
            && HasImplicitClassConversionOperator(argType.TypeName, false, true)
            && argType.TypeName != targetType && IsCxxRecord(targetType))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            std::string wrapperName;
            std::string wrapperError;
            if (RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                              /*copyInit*/ true))
            {
                ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                return CxxConvertingCtorResult::Converted;
            }
            if (!wrapperError.empty())
            {
                refusal = wrapperError;
                return CxxConvertingCtorResult::Refused;
            }
        }

        // A constructor template may be constrained or explicit(bool). Let clang perform
        // copy-initialization before the extracted constructor table can choose a fast path.
        if (!source.TypeAndValue.Pointer && IsCxxRecord(argType.TypeName)
            && argType.TypeName != targetType && IsCxxRecord(targetType))
        {
            if (const auto* info = GetCxxClassInfo(targetType);
                info != nullptr && info->hasCtorTemplate)
            {
                llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = targetType });
                if (objectType == nullptr || !objectType->isSized())
                    return CxxConvertingCtorResult::NotApplicable;
                NamedVariable probe = source;
                probe.TypeAndValue = argType;
                probe.TypeAndValue.VariableName.clear();
                std::string wrapperName;
                std::string wrapperError;
                if (RequestCxxVariadicConstructor(targetType, { probe }, wrapperName, wrapperError,
                                                  /*copyInit*/ true))
                {
                    ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                    return CxxConvertingCtorResult::Converted;
                }
                if (!wrapperError.empty())
                {
                    refusal = wrapperError;
                    return CxxConvertingCtorResult::Refused;
                }
            }
        }

        // A single pointer to a proven C++ record converts as it does at a C++ call argument;
        // the classifier still requires a by-value / const-ref pointer ctor parameter. A `T**`
        // reaches only a `T**`-shaped ctor parameter by [conv.qual], never `T(bool)`.
        if (source.TypeAndValue.Pointer
            && (source.TypeAndValue.ValuePointerDepth() == 1
                || source.TypeAndValue.ValuePointerDepth() == 2)
            && IsCxxRecord(source.TypeAndValue.TypeName) && IsCxxRecord(targetType))
        {
            source.AllowCxxClassPointerCtorConversion = true;
            source.AllowCxxClassPointerBoolCtorConversion =
                source.TypeAndValue.ValuePointerDepth() == 1;
        }
        TypeAndValue param;
        param.TypeName = targetType;
        switch (ClassifyCxxImplicitArgument(source, param, /*cxxByValueParam*/ true,
                                            /*allowTemplateClassConversion*/ false,
                                            allowScalarNarrowing))
        {
        case CxxArgConversion::Convertible:
            return MaterializeImplicitCxxClassArgument(source, param, intoSlot,
                                                       /*allowTemplateClassConversion*/ false,
                                                       allowScalarNarrowing)
                ? CxxConvertingCtorResult::Converted : CxxConvertingCtorResult::NotApplicable;
        case CxxArgConversion::ExplicitCtor:
            refusal = DescribeCxxImplicitArgumentBlock(source, param,
                                                       /*cxxByValueParam*/ true);
            return refusal.empty() ? CxxConvertingCtorResult::NotApplicable
                                   : CxxConvertingCtorResult::Refused;
        case CxxArgConversion::NonConstLvalueRef:
            refusal = DescribeCxxImplicitArgumentBlock(source, param, /*cxxByValueParam*/ true);
            return refusal.empty() ? CxxConvertingCtorResult::NotApplicable
                                   : CxxConvertingCtorResult::Refused;
        default:
            break;
        }
        // Two converting constructors of equal rank (plan point 5): name the ambiguity.
        if (source.TypeAndValue.Pointer || !IsForeignCxxClassWithConstructors(targetType))
            return CxxConvertingCtorResult::NotApplicable;
        if (argType.TypeName.empty() || argType.TypeName == targetType)
            return CxxConvertingCtorResult::NotApplicable;
        NamedVariable rankingArgument = source;
        rankingArgument.TypeAndValue = argType;
        rankingArgument.TypeAndValue.VariableName.clear();
        const std::vector<NamedVariable> rankingArguments{ rankingArgument };
        std::string why;
        TryBindRefusedCxxMember(targetType, "__ctor", 1);
        if (SelectCxxConstructor(targetType, { argType }, why, /*allowNumericConversions*/ true,
                                 &rankingArguments, /*allowExplicit*/ false,
                                 allowScalarNarrowing) == nullptr
            && why.starts_with("matches more than one constructor overload"))
        {
            NamedVariable probe = source;
            probe.TypeAndValue = argType;
            probe.TypeAndValue.VariableName.clear();
            // A tie only narrowing creates (`SCL s = 5;` over SCL(char), SCL(long)) is clang's to
            // name, as the call path does. An equal-rank widening tie keeps CFlat's refusal below.
            bool scalarTableTie = false;
            if (const CxxClassInfo* tieInfo = GetCxxClassInfoWithConstructors(targetType);
                tieInfo != nullptr)
                for (const CxxClassInfo::Structor& candidate : tieInfo->constructors)
                    if (candidate.params.size() == 2 && !candidate.isExplicit && !candidate.isDeleted
                        && ClassifyScalarArgConversion(probe, candidate.params[1], false)
                            == ScalarArgConversion::Narrow)
                        scalarTableTie = true;
            std::string widenWhy;
            if (scalarTableTie && SelectCxxConstructor(targetType, { argType }, widenWhy,
                    /*allowNumericConversions*/ true, nullptr, /*allowExplicit*/ false,
                    /*allowScalarNarrowing*/ false) == nullptr
                && widenWhy.starts_with("matches more than one constructor overload"))
                scalarTableTie = false;
            const bool defaultedCtorTie = HasDefaultedCxxConstructorTie(
                targetType, { argType }, /*allowExplicit*/ false);
            std::string wrapperName;
            std::string wrapperError;
            if ((scalarTableTie || defaultedCtorTie)
                && RequestCxxVariadicConstructor(targetType, { probe }, wrapperName,
                                                                wrapperError, /*copyInit*/ true))
            {
                ConstructThroughCxxCtorWrapper(source, probe, targetType, wrapperName, intoSlot);
                return CxxConvertingCtorResult::Converted;
            }
            if (defaultedCtorTie)
            {
                refusal = wrapperError;
                return CxxConvertingCtorResult::Refused;
            }
            // Clang confirms this tie but omits candidate signatures from the wrapper diagnostic.
            // Keep its other refusals; the typed constructor table below supplies the candidates.
            if (scalarTableTie && !wrapperError.empty()
                && wrapperError.find("ambiguous") == std::string::npos)
            {
                refusal = wrapperError;
                return CxxConvertingCtorResult::Refused;
            }
            const std::string prefix = "matches more than one constructor overload";
            std::string candidates = why.substr(prefix.size());
            if (candidates.starts_with(" (") && candidates.ends_with(")"))
                candidates = candidates.substr(2, candidates.size() - 3);
            refusal = std::format("the implicit conversion from '{}' is ambiguous: C++ class '{}' "
                                  "has more than one converting constructor of equal rank ({}); "
                                  "spell the conversion out as '{}(<argument>)' with a cast argument",
                                  argType.TypeName, DisplayCxxClassName(targetType),
                                  candidates, DisplayCxxClassName(targetType));
            if (!wrapperError.empty()) refusal += "; " + wrapperError;
            return CxxConvertingCtorResult::Refused;
        }
        return CxxConvertingCtorResult::NotApplicable;
}

/*
 * Phase 2 of the shared converting-constructor resolver (internal/plan/converting-constructors.md):
 * a NATIVE struct target. Every native constructor callable with one argument converts, so the
 * position behaves exactly as the spelled `T(source)`: the same overload call, the same argument
 * passing, the same owned result. Proven before anything is emitted: a native struct target, a
 * non-pointer source of another type, and at least one one-argument constructor that the call
 * rules accept for it - every other shape keeps the caller's own path and diagnostic.
 */
LLVMBackend::CxxConvertingCtorResult LLVMBackend::ConvertThroughNativeConvertingCtor(
        NamedVariable& source, const TypeAndValue& target, bool cxxValueClass,
        std::string_view sourceText, bool probeOnly)
{
        using Result = CxxConvertingCtorResult;
        if (target.Pointer || target.ElemPointer || target.IsAlias || target.IsArrayView
            || target.IsInterface || target.IsFunctionPointer || target.IsSimd
            || target.ConstArraySize != 0)
            return Result::NotApplicable;
        const std::string targetName = ResolveTypeAlias(target.TypeName);
        // Phase 3 leftover: a trivially copyable C++ class takes this native value path at a
        // field store and a brace element; its conversion is the C++ resolver's `T(u)` temp.
        if (!targetName.empty() && IsCxxRecord(targetName))
        {
            const TypeAndValue& from = source.TypeAndValue;
            if (probeOnly || !cxxValueClass || !IsCxxTriviallyCopyableRecord(targetName)
                || from.Pointer || from.ElemPointer
                || from.IsArrayView || from.IsFunctionPointer || from.IsInterface
                || source.IsStringLiteral || source.IsTupleLiteral
                || ResolveTypeAlias(from.TypeName) == targetName
                || IsCxxDerivedToBaseValue(from, TypeAndValue{ .TypeName = targetName }, &source))
                return Result::NotApplicable;
            // `0` reaches the resolver as the literal `T(0)` would (a null pointer constant).
            NamedVariable literalSource = source;
            StampLiteralIdentity(literalSource, sourceText);
            std::string refusal;
            const Result verdict = ConvertThroughCxxConvertingCtor(literalSource, targetName,
                nullptr, refusal, /*directInit*/ false, /*allowScalarNarrowing*/ true);
            if (verdict == Result::Refused)
                LogError(std::format("cannot initialize C++ class '{}' from this expression; {}",
                                     DisplayCxxClassName(targetName), refusal));
            if (verdict == Result::Converted) source = std::move(literalSource);
            return verdict;
        }
        if (targetName.empty() || !IsDataStructure(targetName) || IsCxxRecord(targetName)
            || IsCppStructName(targetName) || programTable.contains(targetName)
            || IsCoreUniqueType(targetName) || IsInterfaceType(targetName))
            return Result::NotApplicable;
        const TypeAndValue& from = source.TypeAndValue;
        // A string literal may arrive as a pointer value; `S s = "x";` is `S("x")`.
        auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(source.Primary);
        const bool literalText = source.IsStringLiteral
            || (literal != nullptr && IsStringLiteralConstant(literal));
        if (literalText && targetName == "string") return Result::NotApplicable;
        if (((from.Pointer || from.ElemPointer) && !literalText) || from.IsArrayView
            || from.IsFunctionPointer || source.IsTupleLiteral || source.GenericFunctionValue)
            return Result::NotApplicable;
        llvm::Type* valueType = source.Primary != nullptr ? source.Primary->getType()
            : source.Storage != nullptr ? GetType(from) : nullptr;
        if (valueType == nullptr) return Result::NotApplicable;
        // Typed and loaded the way a call argument is, before the candidates score it.
        NamedVariable argument = source;
        if (argument.BaseType == nullptr) argument.BaseType = valueType;
        // A positional argument: the source's own name must not bind as `name = value`.
        argument.TypeAndValue.VariableName.clear();
        // The literal identity the spelled argument carries ranks `3` as int, as `T(3)` does.
        StampLiteralIdentity(argument, sourceText);
        if (auto* record = llvm::dyn_cast<llvm::StructType>(valueType))
        {
            // Point 6: a same-type source is the copy / move path, never a conversion.
            const std::string fromName = ResolveTypeAlias(from.TypeName);
            if (fromName.empty() || fromName == targetName || IsCxxRecord(fromName)
                || record == GetType(TypeAndValue{ .TypeName = targetName }))
                return Result::NotApplicable;
            // A source that also has `operator T(U)` is two user conversions (C++: ambiguous);
            // unruled for native types, so it keeps the refusal.
            if (auto conversions = functionTable.find(
                    "operator " + SpellType(*this, TypeAndValue{ .TypeName = targetName }));
                conversions != functionTable.end()
                && std::any_of(conversions->second.begin(), conversions->second.end(),
                    [&](const FunctionSymbol& conversion) {
                        return conversion.Parameters.size() == 1
                            && !conversion.Parameters.front().Pointer
                            && ResolveTypeAlias(conversion.Parameters.front().TypeName) == fromName;
                    }))
                return Result::NotApplicable;
        }
        else if (valueType->isIntegerTy() || valueType->isFloatingPointTy())
        {
            // The call-argument shape of a primitive: untyped, its source type kept for
            // inference and ranking only (a scoped enum keeps its identity), as `T(u)` builds it.
            // A call argument may already have that shape (keep its recorded source type).
            if (!from.IsScopedEnum && !IsScopedEnumTypeName(from.TypeName))
            {
                if (!source.HasOriginalArgumentType)
                {
                    argument.OriginalArgumentType = from;
                    argument.HasOriginalArgumentType = true;
                    if (!from.TypeName.empty()) argument.InferSourceTypeName = from.TypeName;
                }
                argument.TypeAndValue.TypeName.clear();
            }
        }
        else if (!literalText)
            return Result::NotApplicable;
        auto candidates = functionTable.find(targetName);
        if (candidates == functionTable.end()) return Result::NotApplicable;
        bool viable = false;
        for (const FunctionSymbol& candidate : candidates->second)
        {
            if (candidate.IsCxx || candidate.IsMethod || candidate.Parameters.empty()) continue;
            const TypeAndValue& parameter = candidate.Parameters.front();
            if (!parameter.Pointer && ResolveTypeAlias(parameter.TypeName) == targetName) continue;
            // A probe types a storage-only source (a named default) without loading it.
            if (argument.Primary == nullptr)
                argument.Primary = probeOnly ? llvm::UndefValue::get(valueType)
                                             : LoadArgStorage(argument);
            auto matched = MatchFunction({ argument }, candidate.Parameters, candidate.Variadic,
                                         /*probe*/ true, &candidate.DefaultArguments);
            if (matched.size() != 1) continue;
            const std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> one = {
                { std::move(matched), candidate } };
            if (!ComputeOverloadFunction(one).second.Parameters.empty())
            {
                viable = true;
                break;
            }
        }
        if (!viable) return Result::NotApplicable;
        if (probeOnly) return Result::Converted;
        llvm::Value* built = CreateOverloadedFunctionCall(targetName, { argument });
        if (built == nullptr) return Result::Refused;
        NamedVariable converted;
        converted.TypeAndValue = TypeAndValue{ .TypeName = target.TypeName };
        converted.Primary = built;
        converted.BaseType = built->getType();
        converted.IsRvalue = true;
        CopyConsumeFacts(converted, source);
        converted.ConsumeBorrowed = source.TypeAndValue.Pointer
            || IsCoreUniqueType(source.TypeAndValue.TypeName) || IsOwningValueType(source.TypeAndValue.TypeName);
        source = std::move(converted);
        return Result::Converted;
}

bool LLVMBackend::NativeConvertingCtorArgument(const NamedVariable& arg, const TypeAndValue& param,
                                               std::string_view sourceText)
{
        if (param.Pointer || param.ElemPointer || param.IsAlias || param.IsRvalueRef
            || param.IsArrayView || param.IsFunctionPointer || param.IsInterface || param.IsSimd
            || param.ConstArraySize != 0 || !HasNativeConvertingCtorCandidate(param.TypeName))
            return false;
        // The probe's own overload ranking is the spelled `T(u)`: it never converts again.
        struct Restore { bool& flag; bool saved; ~Restore() { flag = saved; } }
            restore{ nativeConvertingCtorArgs_, std::exchange(nativeConvertingCtorArgs_, false) },
            restoreBorrow{ noUniqueInterfaceBorrow_, std::exchange(noUniqueInterfaceBorrow_, true) };
        NamedVariable probe = arg;
        return ConvertThroughNativeConvertingCtor(probe, param, /*cxxValueClass*/ false, sourceText,
                                                  /*probeOnly*/ true)
            == CxxConvertingCtorResult::Converted;
}

// Converting-ctor plan part B: the CFlat spelling of a scalar (or non-struct pointer) source that
// would bind a by-value native struct parameter only by bit-passing, else "" (not refused here).
std::string LLVMBackend::UnconvertibleNativeStructSource(const NamedVariable& source,
                                                         llvm::Value* value,
                                                         const TypeAndValue& param,
                                                         bool* pointerSource)
{
        const std::string target = ResolveTypeAlias(param.TypeName);
        // A storage-only source (a named default) is typed by its loaded type.
        llvm::Type* sourceType = value != nullptr ? value->getType() : source.BaseType;
        if (sourceType == nullptr || param.Pointer || param.ElemPointer || param.IsAlias
            || param.IsRvalueRef || param.IsArrayView || param.IsFunctionPointer
            || param.IsInterface || param.IsSimd || param.ConstArraySize != 0
            || !IsDataStructure(target) || IsCxxRecord(target) || IsCoreUniqueType(target)
            || GetType(param) == nullptr || !GetType(param)->isStructTy())
            return {};
        const TypeAndValue& typed = source.HasOriginalArgumentType
            ? source.OriginalArgumentType.get() : source.TypeAndValue;
        const bool scalar = sourceType->isIntegerTy() || sourceType->isFloatingPointTy();
        const bool rawPointer = sourceType->isPointerTy() && typed.Pointer > 0
            && !typed.IsFunctionPointer && !IsDataStructure(ResolveTypeAlias(typed.TypeName))
            && HasNativeConvertingCtorCandidate(target);
        if (!scalar && !rawPointer) return {};
        if (pointerSource != nullptr) *pointerSource = rawPointer;
        // The CFlat spelling of the source, as the direct call's diagnostic names it.
        std::string spelled = SpellType(*this, source.TypeAndValue);
        if (spelled.empty() && source.HasOriginalArgumentType)
            spelled = SpellType(*this, source.OriginalArgumentType);
        if (spelled.empty()) spelled = source.InferSourceTypeName;
        // An untyped literal spells as its C type: '3.5' is a double, '3' an int.
        if (spelled.empty() && llvm::isa<llvm::ConstantFP>(value)) spelled = "double";
        if (spelled.empty())
            spelled = sourceType->isIntegerTy(1) ? "bool"
                : sourceType->isIntegerTy() ? "int"
                : sourceType->isDoubleTy() ? "double"
                : sourceType->isFloatTy() ? "float" : LlvmTypeToTypeName(sourceType);
        return spelled;
}

bool LLVMBackend::RefuseUnconvertibleNativeStructDefault(const NamedVariable& source,
                                                         const TypeAndValue& param, size_t index)
{
        bool pointerSource = false;
        const std::string spelled
            = UnconvertibleNativeStructSource(source, source.Primary, param, &pointerSource);
        if (spelled.empty()) return false;
        const std::string target = SpellType(*this, param);
        // A pointer never converts implicitly, even when a ctor takes it (part A wording).
        if (pointerSource)
            LogErrorMessage("cannot use a default of type '{}' for parameter {} of type '{}': no "
                            "implicit conversion applies here - construct it as '{}(...)'",
                            { spelled, std::to_string(index + 1), target, target });
        else
            LogErrorMessage("cannot use a default of type '{}' for parameter {} of type '{}': no "
                            "constructor of '{}' takes it under the call rules",
                            { spelled, std::to_string(index + 1), target, target });
        return true;
}

bool LLVMBackend::HasNativeConvertingCtorCandidate(const std::string& typeName)
{
        const std::string name = ResolveTypeAlias(typeName);
        auto candidates = functionTable.find(name);
        if (candidates == functionTable.end() || IsCxxRecord(name)) return false;
        return std::any_of(candidates->second.begin(), candidates->second.end(),
            [&](const FunctionSymbol& candidate) {
                return !candidate.IsCxx && !candidate.IsMethod && !candidate.Parameters.empty()
                    && (candidate.Parameters.front().Pointer
                        || ResolveTypeAlias(candidate.Parameters.front().TypeName) != name);
            });
}

bool LLVMBackend::HasNativeConvertingCtorFrom(const std::string& typeName, const std::string& classType)
{
        const std::string name = ResolveTypeAlias(typeName);
        auto candidates = functionTable.find(name);
        if (candidates == functionTable.end()) return false;
        return std::any_of(candidates->second.begin(), candidates->second.end(),
            [&](const FunctionSymbol& candidate) {
                return !candidate.IsCxx && !candidate.IsMethod && candidate.Parameters.size() == 1
                    && !candidate.Parameters[0].Pointer
                    && (candidate.Parameters[0].TypeName == classType
                        || IsCxxBaseOf(candidate.Parameters[0].TypeName, classType));
            });
}

void LLVMBackend::StampLiteralIdentity(NamedVariable& source, std::string_view text)
{
        if (text.empty() || !source.LiteralIdentity.empty()) return;
        bool suffixed = false;
        bool wideDecimal = false;
        const std::string identity = LiteralIdentityForOverload(text, &suffixed, &wideDecimal);
        if (identity.empty()) return;
        source.LiteralIdentity = identity;
        source.LiteralIdentitySuffixed = suffixed;
        source.LiteralSigned = LiteralTextHasSign(text);
        source.LiteralIdentityWideDecimal = wideDecimal;
}

/*
 * One lowering for a whole fixed array: a struct field `T[N] a` and a bare `T[N]` use the same element
 * transfer, so `b = a` means for the array what it means for a one-field struct holding it. Plain
 * elements are one memcpy; the others are a walk that becomes a loop above the unroll limit.
 */
void LLVMBackend::EmitFixedArrayBytes(llvm::Type* arrayType, llvm::Value* dest, llvm::Value* src,
                                      bool clearSource)
{
        const uint64_t bytes = module->getDataLayout().getTypeAllocSize(arrayType);
        if (bytes == 0) return;
        builder->CreateMemCpy(dest, llvm::MaybeAlign(), src, llvm::MaybeAlign(), bytes);
        if (clearSource) ZeroMovedSource(src, arrayType);
}

bool LLVMBackend::FixedArrayElementRunsCxx(const std::string& elemTypeName)
{
        return IsForeignNontrivialCxxClass(elemTypeName) || NeedsCxxLoweringType(elemTypeName)
            || IsLoweredCFlatOnlyStruct(elemTypeName) || generatedCxxRecords_.count(elemTypeName) != 0;
}

bool LLVMBackend::FixedArrayElementIsPlain(const TypeAndValue& array)
{
        if (FixedArrayElementIsAddress(array)) return true;
        return !IsOwningValueType(array.TypeName) && !FixedArrayElementRunsCxx(array.TypeName);
}

bool LLVMBackend::FixedArrayElementIsAddress(const TypeAndValue& array)
{
        return array.Pointer || array.ElemPointer || array.IsArrayView || array.IsSimd;
}

bool LLVMBackend::EmitFixedArrayPairWalk(const std::string& elemTypeName, llvm::Type* arrayType,
        llvm::Value* dest, llvm::Value* src, bool construct,
        const std::function<bool(llvm::Type*, llvm::Value*, llvm::Value*)>& emitElem)
{
        llvm::Type* elemType = nullptr;
        const uint64_t count = PeelFixedArrayType(arrayType, elemType);
        bool emitted = true;
        EmitFixedArrayElementWalk(*builder, dest, elemType, count,
            [&](llvm::Value* destElem, llvm::Value* index) {
                auto* srcElem = builder->CreateInBoundsGEP(elemType, src, { index }, "arrsrc");
                UnwindPartialScope builtElements(*this);
                if (construct) NoteUnwindArrayPrefix(dest, elemType, index, elemTypeName);
                emitted = emitElem(elemType, destElem, srcElem) && emitted;
            });
        return emitted;
}

bool LLVMBackend::EmitFixedArrayMoveConstruct(const std::string& elemTypeName, llvm::Type* arrayType,
                                              llvm::Value* dest, llvm::Value* src, const char* context)
{
        // Every element without a C++ part is relocated: its bytes move and the source is zero-filled.
        if (!FixedArrayElementRunsCxx(elemTypeName))
        {
            EmitFixedArrayBytes(arrayType, dest, src, /*clearSource*/ true);
            return true;
        }
        return EmitFixedArrayPairWalk(elemTypeName, arrayType, dest, src, /*construct*/ true,
            [&](llvm::Type* elemType, llvm::Value* destElem, llvm::Value* srcElem) {
                return EmitLoweredMemberwiseMove(elemTypeName, elemType, destElem, srcElem, context);
            });
}

// The fresh value the type's `copy` overload returns for the object in `src`; null after an error.
llvm::Value* LLVMBackend::EmitCopyOverloadValue(const std::string& typeName, llvm::Type* valueType,
                                                llvm::Value* src)
{
        NamedVariable source;
        source.Storage = src;
        source.BaseType = valueType;
        source.TypeAndValue.TypeName = typeName;
        // Element 0 of a global array folds to the global itself, whose own type is the whole array.
        if (llvm::isa<llvm::GlobalVariable>(src))
            source.Primary = builder->CreateLoad(valueType, src);
        return CreateOverloadedFunctionCall("copy", { source });
}

bool LLVMBackend::EmitFixedArrayCopyConstruct(const std::string& elemTypeName, llvm::Type* arrayType,
                                              llvm::Value* dest, llvm::Value* src, const char* context)
{
        const bool cxxClass = IsForeignNontrivialCxxClass(elemTypeName);
        const bool hasCopy = HasCopyOverloadFor(elemTypeName);
        const bool userCopy = !cxxClass && hasCopy && !memberwiseCopyCache_.contains(elemTypeName);
        const bool lowered = IsLoweredCFlatOnlyStruct(elemTypeName);
        if (!cxxClass && !lowered && !hasCopy && !IsOwningValueType(elemTypeName))
        {
            EmitFixedArrayBytes(arrayType, dest, src, /*clearSource*/ false);
            return true;
        }
        return EmitFixedArrayPairWalk(elemTypeName, arrayType, dest, src, /*construct*/ true,
            [&](llvm::Type* elemType, llvm::Value* destElem, llvm::Value* srcElem) {
                if (cxxClass)
                    return EmitCxxCopyOrMoveConstruct(elemTypeName, destElem, srcElem, false, context,
                                                      {}, false, /*directInit*/ true);
                if (lowered && !userCopy)
                    return EmitLoweredMemberwiseCopy(elemTypeName, elemType, destElem, srcElem, context);
                auto* copied = EmitCopyOverloadValue(elemTypeName, elemType, srcElem);
                if (copied == nullptr) return false;
                StoreCopiedValue(elemTypeName, copied, destElem);
                return true;
            });
}

// Stores a `copy` result into a raw slot. A lowered struct's result already sits in a call temporary,
// which is rebuilt in the slot instead of being copied bytewise out of it.
void LLVMBackend::StoreCopiedValue(const std::string& typeName, llvm::Value* copied, llvm::Value* dest)
{
        if (!IsLoweredCFlatOnlyStruct(typeName) || copied != lastLoweredRetValue_
            || lastLoweredRetTemp_ == nullptr)
        {
            builder->CreateStore(copied, dest);
            return;
        }
        auto* resultTemp = lastLoweredRetTemp_;
        if (resultTemp != dest) resultTemp->replaceAllUsesWith(dest);
        if (lastLoweredRetTemp_ == resultTemp) lastLoweredRetTemp_ = dest;
        UnregisterOwnedStructTemp(resultTemp);
}

// One live slot (a field, or one element of a fixed array) takes the value in `src`: C++ classes run
// operator=, lowered structs recurse, an owning CFlat value is copied or moved before the old one drops.
bool LLVMBackend::EmitSlotAssign(const std::string& typeName, llvm::Type* slotType, llvm::Value* dest,
                                 llvm::Value* src, bool useMove, const char* context)
{
        if ((IsCppStructName(typeName) && IsDataStructure(typeName))
            || IsForeignNontrivialCxxClass(typeName) || IsLoweredCFlatOnlyStruct(typeName))
            return EmitLoweredMemberwiseAssign(typeName, slotType, dest, src, useMove, context);
        llvm::Function* dtor = slotType->isStructTy() && IsDataStructure(typeName)
            ? GetOrCreateFullDestructor(typeName) : nullptr;
        if (dtor == nullptr)
        {
            builder->CreateStore(builder->CreateLoad(slotType, src), dest);
            return true;
        }
        llvm::Value* value = nullptr;
        if (useMove)
        {
            value = builder->CreateLoad(slotType, src);
            builder->CreateStore(llvm::Constant::getNullValue(slotType), src);
        }
        else
        {
            value = EmitCopyOverloadValue(typeName, slotType, src);
            if (value == nullptr) return false;
        }
        builder->CreateCall(dtor->getFunctionType(), dtor, { dest });
        builder->CreateStore(value, dest);
        return true;
}

bool LLVMBackend::EmitFixedArrayAssign(const std::string& elemTypeName, llvm::Type* arrayType,
        llvm::Value* dest, llvm::Value* src, bool useMove, const char* context)
{
        if (!FixedArrayElementRunsCxx(elemTypeName) && !IsOwningValueType(elemTypeName))
        {
            EmitFixedArrayBytes(arrayType, dest, src, /*clearSource*/ false);
            return true;
        }
        return EmitFixedArrayPairWalk(elemTypeName, arrayType, dest, src, /*construct*/ false,
            [&](llvm::Type* elemType, llvm::Value* destElem, llvm::Value* srcElem) {
                return EmitSlotAssign(elemTypeName, elemType, destElem, srcElem, useMove, context);
            });
}

bool LLVMBackend::EmitWholeFixedArrayStore(const TypeAndValue& array, llvm::Type* arrayType,
        llvm::Value* dest, llvm::Value* src, bool assign, bool useMove, bool sameSlotSpelled,
        const char* context)
{
        const bool plain = FixedArrayElementIsPlain(array);
        // `a = a` leaves the array alone. A C++ element still runs operator= on itself, as in clang;
        // a moved owning element hands its value to itself and drops the emptied slot. A copy that only
        // turns out to be a self copy at runtime still copies each element before it drops the old one.
        const bool selfGuard = assign && (plain ? useMove
            : !useMove && sameSlotSpelled && !FixedArrayElementRunsCxx(array.TypeName));
        llvm::BasicBlock* done = nullptr;
        if (selfGuard)
        {
            auto* store = CreateBasicBlock("array.assign.store");
            done = CreateBasicBlock("array.assign.done");
            builder->CreateCondBr(builder->CreateICmpEQ(dest, src), done, store);
            SwitchToBlock(store);
        }
        bool emitted = true;
        if (plain)
            EmitFixedArrayBytes(arrayType, dest, src, /*clearSource*/ useMove);
        else if (assign)
            emitted = EmitFixedArrayAssign(array.TypeName, arrayType, dest, src, useMove, context);
        else if (useMove)
            emitted = EmitFixedArrayMoveConstruct(array.TypeName, arrayType, dest, src, context);
        else
            emitted = EmitFixedArrayCopyConstruct(array.TypeName, arrayType, dest, src, context);
        if (done != nullptr)
        {
            if (IsInsertBlockLive()) CreateJump(done);
            SwitchToBlock(done);
        }
        return emitted;
}

bool LLVMBackend::EmitLoweredMemberwiseMove(const std::string& typeName, llvm::Type* valueType,
                                            llvm::Value* dest, llvm::Value* src,
                                            const char* context, uint64_t skipBefore,
                                            uint64_t skipAfter)
{
        if (valueType->isArrayTy())
            return EmitFixedArrayMoveConstruct(typeName, valueType, dest, src, context);
        UnwindPartialScope movedFields(*this);
        const bool generated = generatedCxxRecords_.count(typeName) != 0;
        const bool wholeWalk = skipBefore == 0 && skipAfter == UINT64_MAX;
        if (!generated && IsForeignNontrivialCxxClass(typeName))
            return EmitCxxCopyOrMoveConstruct(typeName, dest, src, true, context);
        if (generated && wholeWalk)
            return EmitCxxCopyOrMoveConstruct(typeName, dest, src, true, context);
        if (valueType->isStructTy() && NeedsCxxLoweringType(typeName))
        {
            const auto data = GetDataStructure(typeName);
            auto* structType = llvm::cast<llvm::StructType>(valueType);
            const auto* layout = module->getDataLayout().getStructLayout(structType);
            for (size_t i = 0; i < data.StructFields.size()
                 && i < structType->getNumElements(); ++i)
            {
                const uint64_t offset = layout->getElementOffset((unsigned)i);
                if (offset < skipBefore || offset >= skipAfter) continue;
                const auto& field = data.StructFields[i];
                auto* fieldType = structType->getElementType((unsigned)i);
                auto* dstField = builder->CreateStructGEP(structType, dest, (unsigned)i);
                auto* srcField = builder->CreateStructGEP(structType, src, (unsigned)i);
                const bool memberwise = !field.Pointer && !field.ElemPointer && !field.IsArrayView;
                if (memberwise)
                {
                    if (!EmitLoweredMemberwiseMove(field.TypeName, fieldType, dstField, srcField,
                                                   context))
                        return false;
                    if (field.ConstArraySize > 0)
                    {
                        llvm::Type* elemType = nullptr;
                        const uint64_t count = PeelFixedArrayType(fieldType, elemType);
                        NoteUnwindArrayPrefix(dstField, elemType, builder->getInt64(count),
                                              field.TypeName);
                    }
                    else
                        NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField,
                                          field.TypeName);
                    continue;
                }
                auto* value = builder->CreateLoad(fieldType, srcField);
                builder->CreateStore(value, dstField);
                builder->CreateStore(llvm::Constant::getNullValue(fieldType), srcField);
            }
            movedFields.Release();
            return true;
        }
        auto* value = builder->CreateLoad(valueType, src);
        builder->CreateStore(value, dest);
        builder->CreateStore(llvm::Constant::getNullValue(valueType), src);
        movedFields.Release();
        return true;
}

/*
 * RULED 2026-11-18: `Box b = move a` of a [cpp] struct is the implicit move of the WHOLE record as
 * clang defines it. The generated C++ class keeps its fields as an opaque byte block, so clang is
 * asked through a mirror aggregate of the same fields. Only a struct holding a C++ field whose move
 * cflat cannot rank triggers it; every other [cpp] struct's per-field move already is clang's pick.
 */
/*
 * A CFlat move is a byte move that zero-fills the source, so each non-C++ field is modelled by
 * bytes with its C++ analog's triviality and zeroed in the source afterwards: owners (unique,
 * unique<T>, a struct with a dtor or [unique]) get a user move and break clang's memcpy runs, as
 * std::unique_ptr does; raw pointers and dtor-free plain structs stay trivially copyable.
 * Refs, aliases, interfaces, unions with pointers or owners and odd layouts are Refused:
 * today's move stands.
 */
LLVMBackend::CppMirrorField LLVMBackend::ClassifyCppMirrorField(const DeclTypeAndValue& field,
                                                                int depth) const
{
        if (field.IsRvalueRef || field.IsCxxRef() || field.IsAlias || field.IsFlexibleArrayMember
            || field.IsZeroLengthArrayMember || field.IsAnonymousMember
            || field.IsInlineAggregateField)
            return CppMirrorField::Refused;
        if (field.IsUnique || MangledBase(field.TypeName) == "unique")
            return CppMirrorField::OwnedBytes;
        if (field.Pointer || field.ElemPointer || field.IsArrayView) return CppMirrorField::NulledBytes;
        if (field.IsBitfield || field.IsBitfieldStorage || field.IsSimd) return CppMirrorField::Bytes;
        const std::string element = ResolveTypeAlias(field.TypeName);
        if (IsCppStructName(element)
            || (cxxRecords_.count(element) != 0 && generatedCxxRecords_.count(element) == 0))
            return depth == 0 && field.Rare.get().ConstInnerDimensions.empty() ? CppMirrorField::Spelled
                                                                    : CppMirrorField::Refused;
        if ((IsPrimitiveTypeName(element) && element != "void")
            || !ResolveEnumTypeName(element).empty())
            return CppMirrorField::Bytes;
        return ClassifyCppMirrorStruct(element, depth + 1);
}

LLVMBackend::CppMirrorField LLVMBackend::ClassifyCppMirrorStruct(const std::string& typeName,
                                                                 int depth) const
{
        auto found = dataStructures.find(typeName);
        if (depth > 16 || found == dataStructures.end() || found->second.StructType == nullptr
            || found->second.StructType->isOpaque()
            || !found->second.Interfaces.empty() || IsCppStructName(typeName)
            || cxxRecords_.count(typeName) != 0)
            return CppMirrorField::Refused;
        CppMirrorField kind = found->second.Destructor != nullptr
            || HasTypeAnnotation(typeName, "unique") ? CppMirrorField::OwnedBytes
                                                     : CppMirrorField::Bytes;
        for (const auto& field : found->second.StructFields)
        {
            if (field.IsPadding) continue;
            kind = std::max(kind, ClassifyCppMirrorField(field, depth));
            if (kind == CppMirrorField::Refused) break;
        }
        // A union is bytes only when no member needs its source nulled.
        if (found->second.IsUnion && kind != CppMirrorField::Bytes) return CppMirrorField::Refused;
        return kind;
}

bool LLVMBackend::CppStructNeedsClangRecordMove(const std::string& typeName) const
{
        if (CppStructFieldsNeedClangMove(typeName)) return true;
        // The generated move constructor moves the C++ base through clang's pick.
        std::string base;
        return IsCppStructName(typeName) && GetCppStructBase(typeName, base)
            && cxxRecords_.count(base) != 0 && generatedCxxRecords_.count(base) == 0
            && const_cast<LLVMBackend*>(this)->CxxTrivialMoveNeedsTransfer(base, false, false);
}

bool LLVMBackend::CppStructFieldsNeedClangMove(const std::string& typeName) const
{
        if (!IsCppStructName(typeName)) return false;
        auto found = dataStructures.find(typeName);
        if (found == dataStructures.end() || found->second.StructType == nullptr
            || found->second.StructType->isOpaque())
            return false;
        const bool generated = generatedCxxRecords_.count(typeName) != 0;
        bool trigger = false;
        for (const auto& field : found->second.StructFields)
        {
            if ((generated && !field.IsCflatOwned) || field.IsPadding) continue;
            const CppMirrorField kind = ClassifyCppMirrorField(field);
            if (kind == CppMirrorField::Refused) return false;
            if (kind != CppMirrorField::Spelled) continue;
            const std::string element = ResolveTypeAlias(field.TypeName);
            if (IsCppStructName(element))
            {
                if (element != typeName && CppStructNeedsClangRecordMove(element)) trigger = true;
                continue;
            }
            if (cxxRecords_.count(element) != 0 && generatedCxxRecords_.count(element) == 0)
            {
                if (const_cast<LLVMBackend*>(this)->CxxTrivialMoveNeedsTransfer(element, false,
                                                                                 false))
                    trigger = true;
                continue;
            }
        }
        return trigger;
}

llvm::Function* LLVMBackend::RequestCppStructRecordMove(const std::string& typeName)
{
        if (auto known = cppStructRecordMoves_.find(typeName); known != cppStructRecordMoves_.end())
            return known->second.empty() ? nullptr : GetFunction(known->second);
        cppStructRecordMoves_[typeName].clear();
        auto generated = generatedCxxRecords_.find(typeName);
        if (generated == generatedCxxRecords_.end() || generated->second.literalType == nullptr
            || !CppStructFieldsNeedClangMove(typeName))
            return nullptr;
        auto* literal = generated->second.literalType;
        const auto& fields = generated->second.fields;
        if (fields.size() != literal->getNumElements()) return nullptr;
        const auto& dl = module->getDataLayout();
        const auto* layout = dl.getStructLayout(literal);
        std::string body;
        std::string nulls;
        std::vector<std::pair<size_t, uint64_t>> offsets;
        std::vector<std::string> fieldTypes;
        size_t owner = static_cast<size_t>(-1);
        std::vector<size_t> deps;
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const auto& field = fields[i];
            const std::string member = "f" + std::to_string(i);
            auto* elementType = literal->getElementType((unsigned)i);
            const uint64_t size = dl.getTypeAllocSize(elementType).getFixedValue();
            // Padding stays implicit, as in the C++ equivalent: a byte member would join a run.
            if (field.IsPadding) continue;
            const CppMirrorField kind = ClassifyCppMirrorField(field);
            if (kind == CppMirrorField::Refused) return nullptr;
            if (kind != CppMirrorField::Spelled)
            {
                if (size == 0) continue;
                const uint64_t fieldAlign = dl.getABITypeAlign(elementType).value();
                if (kind == CppMirrorField::OwnedBytes)
                    body += std::format("    @OWNED@<{}, {}> {};\n", size, fieldAlign, member);
                else
                    body += std::format("    alignas({}) unsigned char {}[{}];\n", fieldAlign,
                                        member, size);
                // Every non-C++ source field is zero-filled after the move, as a CFlat move does
                // (ruling 2026-10-31); an owner zeroes itself. Runs are chosen before this.
                if (kind != CppMirrorField::OwnedBytes)
                    nulls += std::format(" __builtin_memset(s->{0}, 0, sizeof(s->{0}));", member);
            }
            else
            {
                std::string spelling;
                if (!CxxSpellingForCflatType(ResolveTypeAlias(field.TypeName), spelling))
                    return nullptr;
                body += "    " + spelling + " " + member
                     + (field.ConstArraySize > 0 ? std::format("[{}]", field.ConstArraySize) : "")
                     + ";\n";
                fieldTypes.push_back(ResolveTypeAlias(field.TypeName));
                size_t group = 0;
                if (generatedCxxRecords_.count(fieldTypes.back()) == 0
                    && GetCxxTypeOwnerGroup(fieldTypes.back(), group))
                {
                    if (owner == static_cast<size_t>(-1)) owner = group;
                    else deps.push_back(group);
                }
            }
            offsets.emplace_back(i, layout->getElementOffset((unsigned)i));
        }
        std::string generatedSource;
        std::set<size_t> generatedGroups;
        std::unordered_set<std::string> incomplete;
        GeneratedCxxDefinitionsFor(fieldTypes, generatedSource, generatedGroups, incomplete);
        if (!incomplete.empty()) return nullptr;
        deps.insert(deps.end(), generatedGroups.begin(), generatedGroups.end());
        if (owner == static_cast<size_t>(-1)) owner = FindOrAddCxxImportGroup({}, {});
        CxxRequestGroup group = MakeCxxRequestGroup(owner, deps);
        if (group.headers.empty()) group.label = "<generated C++ struct>";
        const uint64_t hash = HashWrapperKey(typeName + "|record-move|" + body + "|" + nulls);
        const std::string mirror = std::format("__cflat_rmirror_{:016x}", hash);
        const std::string wrapperName = std::format("__cflat_rmove_{:016x}", hash);
        // A CFlat owner moves as bytes and nulls its source; the user move breaks memcpy runs.
        const std::string owned = std::format("__cflat_rowned_{:016x}", hash);
        std::string ownedSource;
        if (body.find("@OWNED@") != std::string::npos)
        {
            ownedSource = std::format("template <unsigned long N, unsigned long A> struct alignas(A) {0} {{\n"
                "    unsigned char b[N];\n"
                "    {0}({0}&& o) noexcept {{ __builtin_memcpy(b, o.b, N); __builtin_memset(o.b, 0, N); }}\n"
                "}};\n", owned);
            for (size_t at = body.find("@OWNED@"); at != std::string::npos; at = body.find("@OWNED@"))
                body.replace(at, 7, owned);
        }
        // The mirror must reproduce the CFlat layout exactly; a mismatch fails the request.
        std::string checks;
        for (const auto& [index, offset] : offsets)
            checks += std::format("static_assert(__builtin_offsetof({}, f{}) == {});\n", mirror,
                                  index, offset);
        const uint64_t align = layout->getAlignment().value();
        const std::string source = "#include <new>\n" + generatedSource + ownedSource
            + std::format("struct alignas({}) {}", align, mirror) + " {\n" + body + "};\n" + checks
            + std::format("static_assert(sizeof({0}) == {1} && alignof({0}) == {2});\n", mirror,
                          dl.getTypeAllocSize(literal).getFixedValue(), align)
            + "extern \"C\" __attribute__((weak)) void " + wrapperName + "(void* p0, void* p1) noexcept"
            + " { " + mirror + "* s = static_cast<" + mirror + "*>(p1); ::new (p0) " + mirror
            + "(static_cast<" + mirror + "&&>(*s));" + nulls + " }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "RECORD_MOVE", signature, error)
            || signature.params.size() != 2)
            return nullptr;
        signature.name = wrapperName;
        RegisterCSignatures({ signature }, group.headers.empty() ? group.label : group.headers.front());
        auto* fn = GetFunction(wrapperName);
        if (fn != nullptr) cppStructRecordMoves_[typeName] = wrapperName;
        return fn;
}

bool LLVMBackend::EmitLoweredMemberwiseCopy(const std::string& typeName, llvm::Type* valueType,
                                            llvm::Value* dest, llvm::Value* src,
                                            const char* context)
{
        if (dest == nullptr || src == nullptr || valueType == nullptr) return false;
        if (IsForeignNontrivialCxxClass(typeName))
            return EmitCxxCopyOrMoveConstruct(typeName, dest, src, false, context);
        if (!IsLoweredCFlatOnlyStruct(typeName)) return false;
        const auto data = GetDataStructure(typeName);
        auto* structType = llvm::dyn_cast<llvm::StructType>(valueType);
        if (structType == nullptr || data.StructType == nullptr) return false;

        auto hasExplicitCopy = [&](const std::string& fieldTypeName) {
            return HasCopyOverloadFor(fieldTypeName)
                && !memberwiseCopyCache_.contains(fieldTypeName);
        };
        auto copyWithUserMethod = [&](const std::string& fieldTypeName, llvm::Type* fieldType,
                                      llvm::Value* dst, llvm::Value* src) {
            auto* copied = EmitCopyOverloadValue(fieldTypeName, fieldType, src);
            if (copied == nullptr) return false;
            StoreCopiedValue(fieldTypeName, copied, dst);
            return true;
        };

        builder->CreateStore(llvm::Constant::getNullValue(valueType), dest);
        UnwindPartialScope copiedFields(*this);
        for (size_t i = 0; i < data.StructFields.size()
             && i < structType->getNumElements(); ++i)
        {
            const auto& field = data.StructFields[i];
            const unsigned element = CxxFieldElementIndex(data, i);
            if (element == std::numeric_limits<unsigned>::max())
            {
                if (!IsForeignNontrivialCxxClass(field.TypeName)) continue;
                auto* dstField = CreateCxxFieldGEP(data, dest, (unsigned)i);
                auto* srcField = CreateCxxFieldGEP(data, src, (unsigned)i);
                const std::string fieldContext = std::format(
                    "in synthesized copy of struct '{}', field '{}'", typeName,
                    field.VariableName);
                if (!EmitCxxCopyOrMoveConstruct(field.TypeName, dstField, srcField, false,
                                                fieldContext.c_str(), {}, false,
                                                /*directInit*/ true))
                    return false;
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField, field.TypeName);
                continue;
            }

            auto* fieldType = structType->getElementType(element);
            auto* dstField = builder->CreateStructGEP(structType, dest, element);
            auto* srcField = builder->CreateStructGEP(structType, src, element);
            if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                || field.IsBitfield || field.IsPadding)
            {
                builder->CreateStore(builder->CreateLoad(fieldType, srcField), dstField);
                continue;
            }
            if (field.ConstArraySize > 0)
            {
                const std::string fieldContext = std::format(
                    "in synthesized copy of struct '{}', field '{}'", typeName,
                    field.VariableName);
                if (!EmitFixedArrayCopyConstruct(field.TypeName, fieldType, dstField, srcField,
                                                 fieldContext.c_str()))
                    return false;
                llvm::Type* elemType = nullptr;
                const uint64_t count = PeelFixedArrayType(fieldType, elemType);
                NoteUnwindArrayPrefix(dstField, elemType, builder->getInt64(count), field.TypeName);
                continue;
            }

            const std::string fieldContext = std::format(
                "in synthesized copy of struct '{}', field '{}'", typeName,
                field.VariableName);
            if (IsForeignNontrivialCxxClass(field.TypeName))
            {
                if (!EmitCxxCopyOrMoveConstruct(field.TypeName, dstField, srcField, false,
                                                 fieldContext.c_str(), {}, false,
                                                /*directInit*/ true))
                    return false;
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField, field.TypeName);
            }
            else if (hasExplicitCopy(field.TypeName))
            {
                if (!copyWithUserMethod(field.TypeName, fieldType, dstField, srcField))
                    return false;
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField, field.TypeName);
            }
            else if (IsLoweredCFlatOnlyStruct(field.TypeName))
            {
                if (!EmitLoweredMemberwiseCopy(field.TypeName, fieldType, dstField, srcField,
                                               fieldContext.c_str()))
                    return false;
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField, field.TypeName);
            }
            else if (HasCopyOverloadFor(field.TypeName) || IsOwningValueType(field.TypeName))
            {
                NamedVariable source;
                source.Storage = srcField;
                source.BaseType = fieldType;
                source.TypeAndValue.TypeName = field.TypeName;
                auto* copied = CreateOverloadedFunctionCall("copy", { source });
                if (copied == nullptr) return false;
                builder->CreateStore(copied, dstField);
                NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, dstField, field.TypeName);
            }
            else
                builder->CreateStore(builder->CreateLoad(fieldType, srcField), dstField);
        }
        copiedFields.Release();
        return true;
}

/*
 * Assignment into a live lowered struct, C++ style: each C++ field runs its own operator=, a
 * nested lowered struct recurses, an owning CFlat value field drops its old value and takes a
 * copy (or the moved value), plain fields copy bitwise. A struct with a user destructor or a
 * `unique` field cannot be assigned field by field: the old value is destroyed and the new one
 * constructed in place, skipped at runtime when the source is the destination itself.
 */
bool LLVMBackend::EmitLoweredMemberwiseAssign(const std::string& typeName, llvm::Type* valueType,
        llvm::Value* dest, llvm::Value* src, bool useMove, const char* context)
{
        if (dest == nullptr || src == nullptr || valueType == nullptr) return false;
        auto cxxAssign = [&](const std::string& cxxType, llvm::Value* dst, llvm::Value* from,
                             const std::string& fieldName) -> bool {
            EnsureCxxAssignmentProjected(cxxType);
            const CxxClassInfo* info = GetCxxClassInfo(cxxType);
            const CxxClassInfo::Structor* op = nullptr;
            if (info != nullptr)
            {
                const auto& overloads = useMove && !info->moveAssignOverloads.empty()
                    ? info->moveAssignOverloads : info->copyAssignOverloads;
                if (!overloads.empty())
                {
                    if (useMove && !info->moveAssignOverloads.empty()) op = &overloads.front();
                    else
                        for (const auto& candidate : overloads)
                            if (candidate.rhsConstRef)
                            {
                                op = &candidate;
                                break;
                            }
                }
                if (op == nullptr)
                {
                    if (useMove && info->hasMoveAssign) op = &info->moveAssign;
                    else if (info->hasCopyAssign && !info->hasTrivialConstCopyAssign)
                        op = &info->copyAssign;
                }
            }
            if (op != nullptr && op->isDeleted)
                LogError("clang: overload resolution selected deleted operator '='");
            // Clang's implicit assignment is trivial and not deleted (no symbol): a byte copy,
            // as EmitCxxCopyOrMoveConstruct byte-copies a trivial implicit copy constructor.
            if (op == nullptr && info != nullptr
                && (useMove ? (info->hasTrivialConstCopyAssign || info->hasTrivialMoveAssign)
                    : (info->hasTrivialConstCopyAssign || info->hasTrivialNonConstCopyAssign)))
            {
                auto* recordType = GetType(TypeAndValue{ .TypeName = cxxType });
                if (recordType != nullptr && recordType->isSized())
                {
                    const auto& layout = module->getDataLayout();
                    builder->CreateMemCpy(dst, layout.getABITypeAlign(recordType), from,
                                          layout.getABITypeAlign(recordType),
                                          layout.getTypeAllocSize(recordType));
                    return true;
                }
            }
            if (op == nullptr)
            {
                if (fieldName.empty())
                    LogError(std::format("cannot {}-assign '{}': the C++ class has no usable "
                        "assignment operator", useMove ? "move" : "copy", DisplayCxxClassName(cxxType)));
                else LogError(std::format("cannot {}-assign struct '{}': field '{}' of C++ class '{}' "
                    "has no usable assignment operator", useMove ? "move" : "copy", typeName,
                    fieldName, DisplayCxxClassName(cxxType)));
                return false;
            }
            return EmitCxxStructorCall(cxxType, *op, dst, { from });
        };
        // A [cpp] struct is assigned member-wise: its generated operator= is not the clang pick.
        if (IsForeignNontrivialCxxClass(typeName) && !IsCppStructName(typeName))
            return cxxAssign(typeName, dest, src, "");
        auto* structType = llvm::dyn_cast<llvm::StructType>(valueType);
        auto data = dataStructures.find(typeName);
        if (structType == nullptr || data == dataStructures.end()) return false;
        const auto& sd = data->second;

        // A [cpp] struct assigns each field through its own operator=, never destroy + rebuild
        // (a rebuild move-constructs C++ fields, which clang's implicit assignment does not).
        bool rebuild = sd.Destructor != nullptr && !IsCppStructName(typeName);
        for (const auto& field : sd.StructFields)
            if (field.IsUnique && !field.IsAlias) rebuild = true;
        if (rebuild)
        {
            auto* doRebuild = CreateBasicBlock("lowered.assign.rebuild");
            auto* done = CreateBasicBlock("lowered.assign.done");
            builder->CreateCondBr(builder->CreateICmpEQ(dest, src), done, doRebuild);
            SwitchToBlock(doRebuild);
            if (auto* dtor = GetOrCreateFullDestructor(typeName))
                builder->CreateCall(dtor->getFunctionType(), dtor, { dest });
            const bool built = useMove
                ? EmitLoweredMemberwiseMove(typeName, valueType, dest, src, context)
                : EmitLoweredMemberwiseCopy(typeName, valueType, dest, src, context);
            if (!built) return false;
            if (IsInsertBlockLive()) CreateJump(done);
            SwitchToBlock(done);
            return true;
        }

        // A scalar field; a fixed-array field takes the shared element walk below.
        auto assignSlot = [&](const LLVMBackend::TypeAndValue& field, llvm::Type* slotType,
                              llvm::Value* dst, llvm::Value* from) -> bool {
            if (IsForeignNontrivialCxxClass(field.TypeName) && !IsCppStructName(field.TypeName))
                return cxxAssign(field.TypeName, dst, from, field.VariableName);
            return EmitSlotAssign(field.TypeName, slotType, dst, from, useMove, context);
        };

        // End of a base's own data: its named fields, anonymous members and unnamed bit-fields.
        // Padding and the empty-class placeholder are no data, so an empty base gives 0 (not the
        // LLVM alloc size 1, which would swallow the derived field at offset 0).
        auto cxxBaseDataExtent = [&](const std::string& baseName) -> uint64_t {
            EnsureCxxAssignmentProjected(baseName);
            auto found = dataStructures.find(baseName);
            if (found == dataStructures.end() || found->second.StructType == nullptr) return 0;
            const auto& baseData = found->second;
            const llvm::StructLayout* layout = module->getDataLayout().getStructLayout(baseData.StructType);
            uint64_t extent = 0;
            for (size_t i = 0; i < baseData.StructFields.size(); ++i)
            {
                const auto& baseField = baseData.StructFields[i];
                // Unnamed storage that is no member (the empty-class placeholder, tail pads)
                // is not data; anonymous members and unnamed bit-fields are.
                if (baseField.IsPadding || baseField.IsAlias) continue;
                if (baseField.VariableName.empty() && !baseField.IsAnonymousMember
                    && !baseField.IsBitfield) continue;
                const unsigned element = CxxFieldElementIndex(baseData, (unsigned)i);
                if (element >= baseData.StructType->getNumElements()) continue;
                extent = std::max<uint64_t>(extent, layout->getElementOffset(element)
                    + module->getDataLayout().getTypeAllocSize(
                        baseData.StructType->getElementType(element)));
            }
            return extent;
        };
        // A [cpp] struct's C++ base subobjects assign through the base's own operator= (clang's
        // implicit assignment); their flattened fields are skipped by the loop below.
        std::vector<std::pair<uint64_t, uint64_t>> baseRanges;
        if (IsCppStructName(typeName))
            if (const CxxClassInfo* classInfo = GetCxxClassInfo(typeName))
                for (const auto& base : classInfo->bases)
                {
                    if (base.isVirtual) continue;
                    auto* baseType = GetType(TypeAndValue{ .TypeName = base.name });
                    if (baseType == nullptr || !baseType->isSized()) continue;
                    baseRanges.emplace_back(base.offsetBytes,
                        base.offsetBytes + cxxBaseDataExtent(base.name));
                    if (!cxxAssign(base.name, EmitCxxBaseAdjust(dest, base.offsetBytes),
                                   EmitCxxBaseAdjust(src, base.offsetBytes), ""))
                        return false;
                }

        for (size_t i = 0; i < sd.StructFields.size(); ++i)
        {
            const unsigned fieldElement = CxxFieldElementIndex(sd, (unsigned)i);
            if (!baseRanges.empty() && fieldElement < structType->getNumElements())
            {
                const uint64_t fieldOffset = module->getDataLayout().getStructLayout(structType)
                    ->getElementOffset(fieldElement);
                const bool inBase = std::any_of(baseRanges.begin(), baseRanges.end(),
                    [&](const auto& range) {
                        return fieldOffset >= range.first && fieldOffset < range.second;
                    });
                if (inBase) continue;
            }
            const auto& field = sd.StructFields[i];
            const unsigned element = CxxFieldElementIndex(sd, (unsigned)i);
            if (element == std::numeric_limits<unsigned>::max()
                && !IsForeignNontrivialCxxClass(field.TypeName))
                continue;
            if (element != std::numeric_limits<unsigned>::max()
                && element >= structType->getNumElements())
                continue;
            auto* fieldType = element == std::numeric_limits<unsigned>::max()
                ? GetType(field) : structType->getElementType(element);
            auto* dstField = CreateCxxFieldGEP(sd, dest, (unsigned)i);
            auto* srcField = CreateCxxFieldGEP(sd, src, (unsigned)i);
            if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                || field.IsBitfield || field.IsPadding || field.IsAlias)
            {
                builder->CreateStore(builder->CreateLoad(fieldType, srcField), dstField);
                continue;
            }
            if (fieldType->isArrayTy() && field.ConstArraySize > 0)
            {
                if (!EmitFixedArrayAssign(field.TypeName, fieldType, dstField, srcField, useMove,
                                          context))
                    return false;
                continue;
            }
            if (!assignSlot(field, fieldType, dstField, srcField)) return false;
        }
        return true;
}

llvm::Function* LLVMBackend::FindCxxWrapperFunction(const std::string& wrapperName)
{
        if (auto symbols = functionTable.find(wrapperName); symbols != functionTable.end())
            for (const FunctionSymbol& symbol : symbols->second)
                if (symbol.External && symbol.UniqueName == wrapperName && symbol.Function != nullptr)
                    return symbol.Function;
        return nullptr;
}

bool LLVMBackend::RequestSameClassCopy(const std::string& typeName, const NamedVariable& source,
                                       bool constSource, SameClassCopyRequest& out,
                                       std::string& error)
{
        error.clear();
        out = {};
        const std::string key = typeName + (constSource ? "|const" : "|lvalue");
        if (auto cached = sameClassCopyRequests_.find(key); cached != sameClassCopyRequests_.end())
        {
            // A memoized wrapper whose module function is gone is requested again.
            if (!cached->second.requested || FindCxxWrapperFunction(cached->second.wrapperName) != nullptr)
            {
                out = cached->second;
                return true;
            }
            sameClassCopyRequests_.erase(cached);
        }
        std::string wrapperName;
        if (!RequestCxxVariadicConstructor(typeName, { source }, wrapperName, error, /*copyInit*/ true))
        {
            if (!error.empty()) return false;
            sameClassCopyRequests_[key] = out;
            return true;
        }
        out.requested = true;
        out.wrapperName = wrapperName;
        if (auto signatures = cxxFunctionSignatures_.find(wrapperName);
            signatures != cxxFunctionSignatures_.end() && !signatures->second.empty())
            out.pick = signatures->second.front().ctorPick;
        sameClassCopyRequests_[key] = out;
        return true;
}

std::string LLVMBackend::NullConditionalCopyRefusal(const std::string& typeName, const llvm::Value* source) const
{
        if (!IsNullConditionalPlace(source)) return {};
        const auto* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr) return {};
        if (!info->hasDeletedCopyCtor)
            for (const auto& ctor : info->constructors)
                if (ctor.isCopyCtor && !ctor.isDeleted && ctor.access != cflat_cinterop::AccessPrivate)
                    return {};
        return LocalizeMessage("cannot read C++ class '{}' by value from a null-conditional '?.' "
            "access: it has no usable copy constructor", { DisplayCxxClassName(typeName) });
}

bool LLVMBackend::RefuseNullConditionalCopy(const std::string& typeName, const llvm::Value* source) const
{
        const std::string why = NullConditionalCopyRefusal(typeName, source);
        if (!why.empty()) LogError(why);
        return !why.empty();
}

bool LLVMBackend::EmitCxxCopyOrMoveConstruct(const std::string& typeName, llvm::Value* dest,
                                             llvm::Value* src, bool useMove, const char* context,
                                             const std::string& displayTypeName,
                                             bool constSource, bool directInit,
                                             bool forceClangPick, bool rvaluePickFallback)
{
        if (dest == nullptr || src == nullptr) return false;
        // Out of a null `p?.c` the destination is default-constructed itself, as C++ `p ? p->c : C()` does.
        if (const auto* defaultCtor = !useMove && IsNullConditionalPlace(src) && IsInsertBlockLive()
                ? FindCxxDefaultCtor(typeName) : nullptr)
            if (NullConditionalCopyRefusal(typeName, src).empty())
            {
                auto* place = llvm::cast<llvm::PHINode>(src);
                auto* copyBlock = CreateBasicBlock("nc.copy");
                auto* defaultBlock = CreateBasicBlock("nc.copy.default");
                auto* doneBlock = CreateBasicBlock("nc.copy.done");
                builder->CreateCondBr(builder->CreateICmpEQ(place, place->getIncomingValue(1)),
                    defaultBlock, copyBlock);
                SwitchToBlock(defaultBlock);
                EmitCxxStructorCall(typeName, *defaultCtor, dest, {});
                CreateJump(doneBlock);
                SwitchToBlock(copyBlock);
                auto* mark = place->getMetadata("cflat.cxx.nc.place");
                place->setMetadata("cflat.cxx.nc.place", nullptr);
                const bool copied = EmitCxxCopyOrMoveConstruct(typeName, dest, src, false, context,
                    displayTypeName, constSource, directInit, forceClangPick, rvaluePickFallback);
                place->setMetadata("cflat.cxx.nc.place", mark);
                CreateJump(doneBlock);
                SwitchToBlock(doneBlock);
                return copied;
            }
        if (IsLoweredCFlatOnlyStruct(typeName))
        {
            auto* valueType = GetType(TypeAndValue{ .TypeName = typeName });
            return useMove
                ? EmitLoweredMemberwiseMove(typeName, valueType, dest, src, context)
                : EmitLoweredMemberwiseCopy(typeName, valueType, dest, src, context);
        }
        // C++ falls back from move to COPY construction when the class declares no move
        // constructor. It never falls back the other way: silently moving where a copy was
        // written would leave the source consumed behind the user's back.
        NamedVariable sourceObject;
        sourceObject.Storage = src;
        sourceObject.TypeAndValue.TypeName = typeName;
        constSource = constSource || CxxConstReceiverKind(sourceObject) != 0;
        sourceObject.IsTopLevelConst = constSource;
        const CxxClassInfo* implicitInfo = GetCxxClassInfo(typeName);
        if (!useMove && !constSource && implicitInfo != nullptr
            && implicitInfo->hasCtorTemplate && implicitInfo->hasTrivialCopyCtor
            && !implicitInfo->hasDeletedCopyCtor
            && cxxTriviallyCopyableRecords_.count(typeName) != 0)
        {
            SameClassCopyRequest request;
            std::string wrapperError;
            if (!RequestSameClassCopy(typeName, sourceObject, constSource, request, wrapperError))
            {
                LogError(std::format(
                    "cannot copy C++ class '{}' {}: clang could not resolve its same-class "
                    "constructor",
                    displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                    context));
                return false;
            }
            if (request.requested && request.pick != cflat_cinterop::CtorPick::CopyOrMove)
            {
                llvm::Function* wrapper = FindCxxWrapperFunction(request.wrapperName);
                if (wrapper == nullptr)
                {
                    LogError(std::format(
                        "cannot copy C++ class '{}' {}: clang selected a constructor but its "
                        "generated wrapper could not be called",
                        displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                        context));
                    return false;
                }
                builder->CreateCall(wrapper->getFunctionType(), wrapper, { dest, src });
                return true;
            }
        }
        // A move expression can select a forwarding constructor template (or be rejected by a
        // deleted move) ahead of the listed move/copy constructors. Ask clang for those sets;
        // the simple ctor table cannot represent template partial ordering or deleted ties.
        const bool movePickNeedsClang = useMove && forceClangPick
            && CxxMovePickNeedsClang(typeName);
        if (movePickNeedsClang)
        {
            sourceObject.IsRvalue = true;
            sourceObject.IsExplicitMove = true;
            std::string wrapperName;
            std::string wrapperError;
            bool noViableCandidate = false;
            if (RequestCxxVariadicConstructor(typeName, { sourceObject }, wrapperName,
                    wrapperError, /*copyInit*/ !directInit, &noViableCandidate))
            {
                if (llvm::Function* wrapper = FindCxxWrapperFunction(wrapperName))
                {
                    builder->CreateCall(wrapper->getFunctionType(), wrapper, { dest, src });
                    return true;
                }
                LogError(std::format(
                    "cannot move C++ class '{}' {}: clang selected a constructor but its "
                    "generated wrapper could not be called",
                    displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                    context));
                return false;
            }
            if (noViableCandidate)
            {
                LogError(std::format(
                    "cannot move C++ class '{}' {}: clang found no usable constructor",
                    displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                    context));
                return false;
            }
            if (!wrapperError.empty())
            {
                if (implicitInfo->hasDeletedMoveCtor
                    && wrapperError.find("deleted constructor") != std::string::npos)
                {
                    LogError(std::format(
                        "cannot move C++ class '{}' {}: its move or copy constructor is deleted - "
                        "pass or hold it by pointer instead",
                        displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                        context));
                    return false;
                }
                LogError(wrapperError);
                return false;
            }
        }
        // A C++ xvalue (return of a local, `move x`) with no move constructor copies through the
        // const copy constructor first (CWG1579); T(T&) only when no const one exists.
        auto fallbackCopyCtor = [&]() -> const CxxClassInfo::Structor* {
            if (useMove && rvaluePickFallback)
                if (const auto* viaRvalue = FindCxxCopyCtor(typeName, true, directInit))
                    return viaRvalue;
            return FindCxxCopyCtor(typeName, constSource, directInit);
        };
        // A const imported-class source (`move k`, k const) never binds T&&: clang copies it.
        // A [cpp] struct has no copy constructor by design and keeps its move.
        const bool bindMove = useMove && (!constSource || IsCppStructName(typeName));
        const CxxClassInfo::Structor* ctor = bindMove ? FindCxxMoveCtor(typeName) : nullptr;
        if (ctor == nullptr) ctor = fallbackCopyCtor();
        // A class first constructed through a generated wrapper (a CFlat closure into
        // std::function) never ran constructor selection: bind its one-argument ctors now.
        if (ctor == nullptr && TryBindRefusedCxxMember(typeName, "__ctor", 1))
        {
            ctor = bindMove ? FindCxxMoveCtor(typeName) : nullptr;
            if (ctor == nullptr) ctor = fallbackCopyCtor();
        }
        if (ctor == nullptr && bindMove) ctor = TryBindCxxGeneratedMoveCtor(typeName);
        if (ctor == nullptr)
        {
            // An implicit trivial copy constructor (clang's verdict) has no symbol: a byte copy.
            if (implicitInfo != nullptr && !implicitInfo->hasDeletedCopyCtor)
            {
                auto* recordType = GetType(TypeAndValue{ .TypeName = typeName });
                if (implicitInfo->hasTrivialCopyCtor && recordType != nullptr
                    && recordType->isSized())
                {
                    const auto& layout = module->getDataLayout();
                    builder->CreateMemCpy(dest, layout.getABITypeAlign(recordType), src,
                                          layout.getABITypeAlign(recordType),
                                          layout.getTypeAllocSize(recordType));
                    return true;
                }
            }
        }
        if (ctor == nullptr)
        {
            const CxxClassInfo* info = GetCxxClassInfo(typeName);
            // A CFlat struct holding a nontrivial C++ field is not a C++ class: say so.
            if (info == nullptr && dataStructures.contains(typeName))
            {
                LogError(std::format(
                    "cannot {} struct '{}' {}: it holds a C++ field that is not trivially "
                    "relocatable, and member-wise {} of such a struct is not supported - "
                    "pass or hold it by pointer instead",
                    useMove ? "move" : "copy",
                    displayTypeName.empty() ? typeName : displayTypeName, context,
                    useMove ? "move" : "copy"));
                return false;
            }
            const bool hasExplicitCopy = !useMove && !directInit && info != nullptr
                && std::any_of(info->constructors.begin(), info->constructors.end(),
                    [](const CxxClassInfo::Structor& candidate) {
                        return candidate.isCopyCtor && candidate.isExplicit;
                    });
            if (hasExplicitCopy)
            {
                std::string wrapperName;
                std::string wrapperError;
                if (!RequestCxxVariadicConstructor(typeName, { sourceObject }, wrapperName,
                                                   wrapperError, /*copyInit*/ true))
                {
                    if (!wrapperError.empty())
                    {
                        LogError(wrapperError);
                        return false;
                    }
                }
                else if (llvm::Function* wrapper = FindCxxWrapperFunction(wrapperName))
                {
                    builder->CreateCall(wrapper->getFunctionType(), wrapper, { dest, src });
                    return true;
                }
            }
            if (constSource && FindCxxCopyCtor(typeName) != nullptr)
            {
                // The listed copy-ctor set omits some clang-valid one-argument constructors.
                // Ask clang lazily when const-source copy selection found no listed candidate.
                NamedVariable constCopySource = sourceObject;
                constCopySource.IsTopLevelConst = true;
                std::string wrapperName;
                std::string wrapperError;
                if (RequestCxxVariadicConstructor(typeName, { constCopySource }, wrapperName,
                                                  wrapperError, /*copyInit*/ true))
                {
                    llvm::Function* wrapper = nullptr;
                    if (auto symbols = functionTable.find(wrapperName);
                        symbols != functionTable.end())
                        for (const FunctionSymbol& symbol : symbols->second)
                            if (symbol.External && symbol.UniqueName == wrapperName
                                && symbol.Function != nullptr)
                            {
                                wrapper = symbol.Function;
                                break;
                            }
                    if (wrapper != nullptr)
                    {
                        builder->CreateCall(wrapper->getFunctionType(), wrapper, { dest, src });
                        return true;
                    }
                    LogError(std::format(
                        "cannot copy C++ class '{}' {}: clang selected a const-source constructor "
                        "but its generated wrapper could not be called",
                        displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                        context));
                    return false;
                }
                LogError(std::format(
                    "cannot copy C++ class '{}' {} from a const source: no copy constructor "
                    "accepts a const source",
                    displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName,
                    context));
                return false;
            }
            if (!useMove && RefuseNullConditionalCopy(typeName, src)) return false;
            const bool deleted = info != nullptr && info->hasDeletedCopyCtor;
            LogError(std::format(
                "cannot {} C++ class '{}' {}: its {} constructor is {} - "
                "pass or hold it by pointer instead",
                useMove ? "move" : "copy",
                displayTypeName.empty() ? DisplayCxxClassName(typeName) : displayTypeName, context,
                useMove ? "move or copy" : "copy",
                deleted ? "deleted" : "not accessible from the imported header"));
            return false;
        }
        if (!EmitCxxStructorCall(typeName, *ctor, dest, { src })) return false;
        return !useMove || ResetMovedStdFunctionSource(typeName, src);
    }

bool LLVMBackend::EmitCxxByValueParamConstruct(const std::string& typeName, llvm::Value* dest,
                                                llvm::Value* src, bool useMove,
                                                const char* context, bool constSource)
{
        const bool movePickNeedsClang = useMove && CxxMovePickNeedsClang(typeName);
        if (IsForeignNontrivialCxxClass(typeName) || movePickNeedsClang)
            return EmitCxxCopyOrMoveConstruct(typeName, dest, src, useMove, context, {},
                                              constSource, false, movePickNeedsClang);
        if (!HasForeignNontrivialCxxField(typeName)) return false;
        if (!useMove)
        {
            if (IsLoweredCFlatOnlyStruct(typeName))
            {
                auto* valueType = GetType(TypeAndValue{ .TypeName = typeName });
                if (!IsCopyableType(typeName))
                    return EmitLoweredMemberwiseMove(typeName, valueType, dest, src,
                                                     "into a by-value parameter");
                if (HasCopyOverloadFor(typeName))
                {
                    NamedVariable source;
                    source.Storage = src;
                    source.BaseType = valueType;
                    source.TypeAndValue.TypeName = typeName;
                    auto* copied = CreateOverloadedFunctionCall("copy", { source });
                    if (copied == nullptr) return false;
                    builder->CreateStore(copied, dest);
                    return true;
                }
                return EmitLoweredMemberwiseCopy(typeName, valueType, dest, src, context);
            }
            auto* copyFn = GetOrCreateMemberwiseCopy(typeName);
            if (copyFn == nullptr) return false;
            auto* copied = builder->CreateCall(copyFn,
                { builder->CreateLoad(GetType(TypeAndValue{ .TypeName = typeName }), src) },
                "cxx.holder.copy");
            builder->CreateStore(copied, dest);
            return true;
        }

        if (IsLoweredCFlatOnlyStruct(typeName))
            return EmitLoweredMemberwiseMove(typeName,
                GetType(TypeAndValue{ .TypeName = typeName }), dest, src, context);

        auto* holderTy = GetType(TypeAndValue{ .TypeName = typeName });
        builder->CreateStore(builder->CreateLoad(holderTy, src), dest);
        std::function<bool(const std::string&, llvm::Value*, llvm::Value*)> moveFields;
        moveFields = [&](const std::string& name, llvm::Value* target, llvm::Value* source) {
            auto it = dataStructures.find(name);
            if (it == dataStructures.end() || it->second.StructType == nullptr) return true;
            for (unsigned i = 0; i < it->second.StructFields.size(); ++i)
            {
                const auto& field = it->second.StructFields[i];
                const unsigned element = CxxFieldElementIndex(it->second, i);
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsSimd
                    || field.IsBitfield || field.IsPadding) continue;
                if (field.ConstArraySize > 0)
                {
                    if (element == std::numeric_limits<unsigned>::max()) continue;
                    auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(
                        it->second.StructType->getElementType(element));
                    if (arrayTy == nullptr) continue;
                    auto* dstArray = CreateCxxFieldGEP(it->second, target, i);
                    auto* srcArray = CreateCxxFieldGEP(it->second, source, i);
                    for (uint64_t n = 0; n < arrayTy->getNumElements(); ++n)
                    {
                        llvm::Value* indices[] = { builder->getInt32(0),
                            builder->getInt32(static_cast<uint32_t>(n)) };
                        auto* dstElement = builder->CreateInBoundsGEP(arrayTy, dstArray, indices);
                        auto* srcElement = builder->CreateInBoundsGEP(arrayTy, srcArray, indices);
                        if (IsForeignNontrivialCxxClass(field.TypeName))
                        {
                            if (!EmitCxxCopyOrMoveConstruct(field.TypeName, dstElement, srcElement,
                                    true, context)) return false;
                        }
                        else if (HasForeignNontrivialCxxField(field.TypeName)
                            && !moveFields(field.TypeName, dstElement, srcElement)) return false;
                    }
                    continue;
                }
                if (IsForeignNontrivialCxxClass(field.TypeName))
                {
                    auto* dstField = CreateCxxFieldGEP(it->second, target, i);
                    auto* srcField = CreateCxxFieldGEP(it->second, source, i);
                    if (!EmitCxxCopyOrMoveConstruct(field.TypeName, dstField, srcField, true,
                            context)) return false;
                }
                else if (HasForeignNontrivialCxxField(field.TypeName)
                    && !moveFields(field.TypeName,
                        CreateCxxFieldGEP(it->second, target, i),
                        CreateCxxFieldGEP(it->second, source, i))) return false;
            }
            return true;
        };
        return moveFields(typeName, dest, src);
    }

bool LLVMBackend::CxxObjectSizeAndAlign(const std::string& typeName, uint64_t& size, uint64_t& align)
{
        TypeAndValue tv{ .TypeName = typeName };
        llvm::Type* t = GetType(tv);
        if (t == nullptr || !t->isSized()) return false;
        align = GetEffectiveAlignmentForType(typeName, t);
        size = GetEffectiveAllocSize(t, align);
        return true;
    }

llvm::Function* LLVMBackend::GetCxxOperatorNew(bool overAligned)
{
        // Itanium `_Znwm` / MS `??2@YAPEAX_K@Z`: operator new(size_t[, std::align_val_t]).
        const char* name = targetWindows_
            ? (overAligned ? "??2@YAPEAX_KW4align_val_t@std@@@Z" : "??2@YAPEAX_K@Z")
            : (overAligned ? "_ZnwmSt11align_val_t" : "_Znwm");
        if (llvm::Function* existing = module->getFunction(name)) return existing;
        auto* i64 = builder->getInt64Ty();
        auto* ptr = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Type*> params{ i64 };
        if (overAligned) params.push_back(i64);   // std::align_val_t is a size_t-sized enum
        auto* fnTy = llvm::FunctionType::get(ptr, params, false);
        return llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage, name, module.get());
    }

llvm::Function* LLVMBackend::GetCxxOperatorDelete(bool overAligned)
{
        // Itanium `_ZdlPvm` / MS `??3@YAXPEAX_K@Z`: operator delete(void*, size_t[, align_val_t]).
        const char* name = targetWindows_
            ? (overAligned ? "??3@YAXPEAX_KW4align_val_t@std@@@Z" : "??3@YAXPEAX_K@Z")
            : (overAligned ? "_ZdlPvmSt11align_val_t" : "_ZdlPvm");
        if (llvm::Function* existing = module->getFunction(name)) return existing;
        auto* i64 = builder->getInt64Ty();
        auto* ptr = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Type*> params{ ptr, i64 };
        if (overAligned) params.push_back(i64);
        auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), params, false);
        return llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage, name, module.get());
    }

llvm::Function* LLVMBackend::GetCxxOperatorNewArray(bool overAligned)
{
        // Itanium `_Znam` / MS `??_U@YAPEAX_K@Z`: operator new[](size_t[, std::align_val_t]).
        const char* name = targetWindows_
            ? (overAligned ? "??_U@YAPEAX_KW4align_val_t@std@@@Z" : "??_U@YAPEAX_K@Z")
            : (overAligned ? "_ZnamSt11align_val_t" : "_Znam");
        if (llvm::Function* existing = module->getFunction(name)) return existing;
        auto* i64 = builder->getInt64Ty();
        std::vector<llvm::Type*> params{ i64 };
        if (overAligned) params.push_back(i64);
        auto* fnTy = llvm::FunctionType::get(cflat_llvm::PointerTo(builder->getInt8Ty()), params, false);
        return llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage, name, module.get());
    }

llvm::Function* LLVMBackend::GetCxxOperatorDeleteArray(bool overAligned)
{
        // Itanium `_ZdaPv` / MS `??_V@YAXPEAX@Z`: operator delete[](void*[, std::align_val_t]).
        // The unsized form: a CFlat array block carries no cookie to recover the size from.
        const char* name = targetWindows_
            ? (overAligned ? "??_V@YAXPEAXW4align_val_t@std@@@Z" : "??_V@YAXPEAX@Z")
            : (overAligned ? "_ZdaPvSt11align_val_t" : "_ZdaPv");
        if (llvm::Function* existing = module->getFunction(name)) return existing;
        std::vector<llvm::Type*> params{ cflat_llvm::PointerTo(builder->getInt8Ty()) };
        if (overAligned) params.push_back(builder->getInt64Ty());
        auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), params, false);
        return llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage, name, module.get());
    }

const char* LLVMBackend::SizeTypeSpelling() const
{
        return targetWindows_ ? "u64" : "ulong";
}

std::string LLVMBackend::UnusableUniqueDeleteMessage(const std::string& pointee) const
{
        return std::format("'unique' on C++ class '{}' names std::unique_ptr<{}>, which has no suitable "
                           "'operator delete' - its only class-scope 'operator delete' is not a usual "
                           "deallocation function (the second parameter must be size_t)",
                           SpellType(*this, TypeAndValue{ .TypeName = pointee }),
                           SpellType(*this, TypeAndValue{ .TypeName = pointee }));
}

std::string LLVMBackend::UnusableUniqueSpellingError(const std::string& base,
                                                    const std::vector<std::string>& args) const
{
        if (base != "unique" || args.size() != 1 || !IsCxxUniquePtrPointee(args[0])) return {};
        const std::string pointee = ResolveTypeAlias(args[0]);
        return ClassDeleteUnusable(pointee) ? UnusableUniqueDeleteMessage(pointee) : std::string();
}

bool LLVMBackend::IsUsualSizedDeleteParam(const TypeAndValue& p) const
{
        return !p.Pointer && p.ValuePointerDepth() == 0 && p.TypeName == SizeTypeSpelling();
}

bool LLVMBackend::ClassDeleteUnusable(const std::string& typeName) const
{
        // The first scope declaring operator delete decides (its non-usual deletes hide the base's).
        std::vector<std::string> work{ typeName };
        std::set<std::string> seen;
        for (size_t i = 0; i < work.size(); ++i)
        {
            const std::string cls = work[i];
            if (!seen.insert(cls).second) continue;
            const CxxClassInfo* info = GetCxxClassInfo(cls);
            // A C++ class's own deletes: non-usual ones are never projected, so the record decides.
            if (info != nullptr && info->hasClassDelete) return !info->hasUsualClassDelete;
            auto it = functionTable.find(cls + ".operator delete");
            bool declared = false, usual = false;
            if (it != functionTable.end())
                for (const FunctionSymbol& sym : it->second)
                {
                    if (sym.IsCxx) continue;   // projected base member, not declared by this class
                    declared = true;
                    if (sym.Variadic || sym.Parameters.empty() || !sym.Parameters[0].Pointer) continue;
                    if (sym.Parameters.size() == 1
                        || (sym.Parameters.size() == 2 && IsUsualSizedDeleteParam(sym.Parameters[1])))
                        usual = true;
                }
            if (declared) return !usual;
            if (info != nullptr)
                for (const CxxClassInfo::BaseRef& b : info->bases)
                    if (!b.isVirtual) work.push_back(b.name);
        }
        return false;
}

const LLVMBackend::FunctionSymbol* LLVMBackend::FindCxxClassAllocFunction(
    const std::string& typeName, const std::string& opName, bool& sized)
{
        /*
         * C++ name lookup for a class-scope allocation function: the class, then its bases, and
         * the FIRST scope declaring the name wins (a base's operator is inherited). Within that
         * scope the usual forms were the only ones exported: operator new(size_t) and operator
         * delete(void*) / (void*, size_t), where a class-scope delete prefers the unsized one.
         */
        sized = false;
        const bool isDelete = opName == "operator delete" || opName == "operator delete[]";
        std::vector<std::string> work{ typeName };
        std::set<std::string> seen;
        for (size_t i = 0; i < work.size(); ++i)
        {
            const std::string cls = work[i];
            if (!seen.insert(cls).second) continue;
            EnsureCxxMemberProjected(cls, opName);
            auto it = functionTable.find(cls + "." + opName);
            if (it != functionTable.end() && !it->second.empty())
            {
                const FunctionSymbol* unsized = nullptr;
                const FunctionSymbol* withSize = nullptr;
                for (const FunctionSymbol& sym : it->second)
                {
                    if (!sym.IsCxx || sym.IsMethod || sym.Function == nullptr) continue;
                    if (sym.Parameters.size() == 1 && unsized == nullptr) unsized = &sym;
                    else if (sym.Parameters.size() == 2 && withSize == nullptr
                             && (!isDelete || IsUsualSizedDeleteParam(sym.Parameters[1])))
                        withSize = &sym;
                }
                if (unsized != nullptr) return unsized;
                sized = withSize != nullptr;
                return withSize;
            }
            if (const CxxClassInfo* info = GetCxxClassInfo(cls))
                for (const CxxClassInfo::BaseRef& b : info->bases)
                    if (!b.isVirtual) work.push_back(b.name);
        }
        return nullptr;
    }

bool LLVMBackend::HasCflatClassAllocFunction(const std::string& typeName, const std::string& opName)
{
        // Projected base members share this table entry; only CFlat-declared ones answer here.
        auto it = functionTable.find(typeName + "." + opName);
        if (it == functionTable.end()) return false;
        for (const FunctionSymbol& sym : it->second)
            if (!sym.IsCxx) return true;
        return false;
    }

bool LLVMBackend::CxxClassUsesCxxAllocator(const std::string& typeName)
{
        if (typeName.empty() || GetCxxClassInfo(typeName) == nullptr) return false;
        if (IsForeignNontrivialCxxClass(typeName)
            || IsForeignCxxClassWithUserDeclaredConstructor(typeName)) return true;
        bool sized = false;
        for (const char* op : { "operator new", "operator delete", "operator new[]", "operator delete[]" })
            if (FindCxxClassAllocFunction(typeName, op, sized) != nullptr) return true;
        return false;
    }

llvm::Value* LLVMBackend::CallCxxClassAllocFunction(const FunctionSymbol& sym,
                                                    std::vector<llvm::Value*> args, bool mayUnwind)
{
        llvm::Function* fn = sym.Function;
        llvm::FunctionType* fty = fn->getFunctionType();
        if (fty->getNumParams() != args.size()) return nullptr;
        for (unsigned i = 0; i < args.size(); ++i)
        {
            llvm::Type* want = fty->getParamType(i);
            if (want->isIntegerTy()) args[i] = builder->CreateZExtOrTrunc(args[i], want);
            else if (want->isPointerTy()) args[i] = builder->CreateBitCast(args[i], want);
        }
        return CreateCallOrInvoke(fty, fn, args, mayUnwind && !sym.IsNoexcept,
                                  fty->getReturnType()->isVoidTy() ? "" : "cxx.clsalloc");
    }

llvm::Value* LLVMBackend::EmitCxxHeapAllocate(const std::string& typeName)
{
        uint64_t size = 0, align = 0;
        if (!CxxObjectSizeAndAlign(typeName, size, align)) return nullptr;
        // A CFlat-declared operator new on the class itself hides the base's: CFlat's call.
        if (HasCflatClassAllocFunction(typeName, "operator new"))
        {
            LLVMBackend::NamedVariable szArg;
            szArg.Primary = builder->getInt64(size);
            szArg.BaseType = szArg.Primary->getType();
            return CreateOverloadedFunctionCall(typeName + ".operator new", { szArg });
        }
        // A class-scope operator new (own or inherited) replaces the global one.
        bool sized = false;
        if (const FunctionSymbol* cls = FindCxxClassAllocFunction(typeName, "operator new", sized))
            return CallCxxClassAllocFunction(*cls, { builder->getInt64(size) }, true);
        const bool overAligned = align > kDefaultNewAlign;
        llvm::Function* fn = GetCxxOperatorNew(overAligned);
        std::vector<llvm::Value*> args{ builder->getInt64(size) };
        if (overAligned) args.push_back(builder->getInt64(align));
        // operator new throws std::bad_alloc through this frame.
        return CreateCallOrInvoke(fn->getFunctionType(), fn, args, /*mayUnwind=*/true, "cxx.new");
    }

void LLVMBackend::EmitCxxHeapFree(const std::string& typeName, llvm::Value* ptr)
{
        uint64_t size = 0, align = 0;
        if (ptr == nullptr || !CxxObjectSizeAndAlign(typeName, size, align)) return;
        // Only non-usual deletes: no deallocator is suitable, and the release calls nothing (as clang).
        if (ClassDeleteUnusable(typeName)) return;
        auto* voidPtr = builder->CreateBitCast(ptr, cflat_llvm::PointerTo(builder->getInt8Ty()));
        // A CFlat-declared operator delete on the class itself hides the base's C++ ones.
        if (HasCflatClassAllocFunction(typeName, "operator delete"))
        {
            EmitUserNewHeapFree(typeName, voidPtr, builder->getInt64(size));
            return;
        }
        bool sized = false;
        if (const FunctionSymbol* cls = FindCxxClassAllocFunction(typeName, "operator delete", sized))
        {
            std::vector<llvm::Value*> args{ voidPtr };
            if (sized) args.push_back(builder->getInt64(size));
            CallCxxClassAllocFunction(*cls, args, false);
            return;
        }
        const bool overAligned = align > kDefaultNewAlign;
        llvm::Function* fn = GetCxxOperatorDelete(overAligned);
        std::vector<llvm::Value*> args{ voidPtr, builder->getInt64(size) };
        if (overAligned) args.push_back(builder->getInt64(align));
        builder->CreateCall(fn->getFunctionType(), fn, args);
    }

llvm::Value* LLVMBackend::EmitCxxHeapAllocateArray(const std::string& typeName, llvm::Value* bytes,
                                                   uint64_t allocAlign)
{
        uint64_t size = 0, align = 0;
        if (bytes == nullptr || !CxxObjectSizeAndAlign(typeName, size, align)) return nullptr;
        bytes = builder->CreateZExtOrTrunc(bytes, builder->getInt64Ty());
        // `new T[n]` looks up operator new[] only: a class-scope operator new never applies.
        bool sized = false;
        if (const FunctionSymbol* cls = FindCxxClassAllocFunction(typeName, "operator new[]", sized))
            return CallCxxClassAllocFunction(*cls, { bytes }, true);
        align = std::max(align, allocAlign);
        const bool overAligned = align > kDefaultNewAlign;
        llvm::Function* fn = GetCxxOperatorNewArray(overAligned);
        std::vector<llvm::Value*> args{ bytes };
        if (overAligned) args.push_back(builder->getInt64(align));
        return CreateCallOrInvoke(fn->getFunctionType(), fn, args, /*mayUnwind=*/true, "cxx.newarr");
    }

bool LLVMBackend::EmitCxxHeapFreeArray(const std::string& typeName, llvm::Value* ptr,
                                       llvm::Value* count, uint64_t allocAlign)
{
        uint64_t size = 0, align = 0;
        if (ptr == nullptr || !CxxObjectSizeAndAlign(typeName, size, align)) return true;
        auto* voidPtr = builder->CreateBitCast(ptr, cflat_llvm::PointerTo(builder->getInt8Ty()));
        bool sized = false;
        if (const FunctionSymbol* cls = FindCxxClassAllocFunction(typeName, "operator delete[]", sized))
        {
            std::vector<llvm::Value*> args{ voidPtr };
            if (sized)
            {
                // No cookie: the size is the element count times the stride, so it must be known.
                if (count == nullptr) return false;
                args.push_back(builder->CreateMul(
                    builder->CreateZExtOrTrunc(count, builder->getInt64Ty()), builder->getInt64(size)));
            }
            CallCxxClassAllocFunction(*cls, args, false);
            return true;
        }
        align = std::max(align, allocAlign);
        const bool overAligned = align > kDefaultNewAlign;
        llvm::Function* fn = GetCxxOperatorDeleteArray(overAligned);
        std::vector<llvm::Value*> args{ voidPtr };
        if (overAligned) args.push_back(builder->getInt64(align));
        builder->CreateCall(fn->getFunctionType(), fn, args);
        return true;
    }

void LLVMBackend::EmitCxxHeapFreeCounted(const std::string& typeName, llvm::Value* ptr,
                                         llvm::Value* count, uint64_t allocAlign)
{
        // A raw array count < 0 (or none) marks a single object; >= 0 a `new T[n]` block.
        if (count == nullptr) { EmitCxxHeapFree(typeName, ptr); return; }
        count = builder->CreateSExtOrTrunc(count, builder->getInt64Ty());
        if (auto* c = llvm::dyn_cast<llvm::ConstantInt>(count))
        {
            if (c->isNegative()) EmitCxxHeapFree(typeName, ptr);
            else EmitCxxHeapFreeArray(typeName, ptr, count, allocAlign);
            return;
        }
        auto* fn = builder->GetInsertBlock()->getParent();
        auto* arrBB = llvm::BasicBlock::Create(*context, "cxxfree.arr", fn);
        auto* oneBB = llvm::BasicBlock::Create(*context, "cxxfree.one", fn);
        auto* doneBB = llvm::BasicBlock::Create(*context, "cxxfree.done", fn);
        builder->CreateCondBr(builder->CreateICmpSGE(count, builder->getInt64(0)), arrBB, oneBB);
        builder->SetInsertPoint(arrBB);
        EmitCxxHeapFreeArray(typeName, ptr, count, allocAlign);
        builder->CreateBr(doneBB);
        builder->SetInsertPoint(oneBB);
        EmitCxxHeapFree(typeName, ptr);
        builder->CreateBr(doneBB);
        builder->SetInsertPoint(doneBB);
    }

// Scalar targets a conversion operator may name, most-preferred first. 'int' precedes 'u32'
// so a signed spelling wins when two spellings share one LLVM type.
const std::vector<std::string>& LLVMBackend::ScalarConversionSpellings()
{
        static const std::vector<std::string> spellings = {
            "bool", "int", "i64", "u32", "u64", "double", "longdouble", "float", "char",
            "short", "long", "ulong", "u8", "i8", "u16", "wchar", "c16", "c32" };
        return spellings;
}

/*
 * Conversion-OPERATOR direction of a user-defined conversion: the source is a C++ (or CFlat
 * struct) value carrying `operator D`, and the destination is an ordinary CFlat type. This is
 * the mirror of CanImplicitlyConstructCxxClass, which converts INTO a C++ class through a
 * CONSTRUCTOR; the two are kept apart deliberately.
 *
 * Returns the registration name of the operator to call ("operator bool", or the
 * "<Type>.operator bool" member spelling), and reports through `needsStandardConversion`
 * whether the result still needs ONE standard conversion to reach `dest` (C++ allows exactly
 * one after a user-defined conversion).
 */
namespace
{
// CXXCALL4: a C++ `const T&` parameter of a scalar T binds the converted value ([dcl.init.ref]
// 5.4.1 for a non-class referent), so the conversion is judged against the referent. CXXCALL5:
// an enum T too (`enumReferent`); `wantConst` false asks for a non-const lvalue `T&` instead.
bool IsCxxScalarReferenceDest(const LLVMBackend::TypeAndValue& dest, bool enumReferent, bool wantConst)
{
        return dest.Pointer && dest.IsAlias && !dest.IsRvalueRef && dest.CxxConstRef() == wantConst
            && (wantConst || dest.IsCxxRef())
            && !dest.IsCxxRefToPointer && !dest.ElemPointer && !dest.IsArrayView
            && !dest.IsFunctionPointer && !dest.IsInterface && dest.CxxReferentLevel() == 0
            && dest.TypeName != "void" && (enumReferent || LLVMBackend::IsPrimitiveTypeName(dest.TypeName));
}
}

void LLVMBackend::CxxClassScalarSlotDest(const TypeAndValue& slot, TypeAndValue& dest) const
{
        dest = slot;
        const std::string enumKey = ResolveEnumTypeName(slot.TypeName);
        if (enumKey.empty()) return;
        if (dest.Rare.get().EnumBacking.empty())
        {
            std::string backing = GetEnumBackingType(enumKey);
            if (!backing.empty() || dest.Rare.engaged()) dest.Rare.mut().EnumBacking = std::move(backing);
        }
}

std::string LLVMBackend::CxxConversionOperatorTo(const std::string& sourceTypeName,
                                                 const TypeAndValue& dest,
                                                 bool allowExplicit,
                                                 bool* needsStandardConversion,
                                                 bool* ambiguous,
                                                 std::vector<std::string>* ambiguousCandidates,
                                                 const NamedVariable* receiver,
                                                 bool* derivedResult,
                                                 bool allowTemplateRequest,
                                                 bool allowNonzeroDerivedOffset,
                                                 int* standardConversionRank,
                                                 std::string* selectedIdentity,
                                                 bool allowPointerToVoidStandardConversion) const
{
        if (needsStandardConversion != nullptr) *needsStandardConversion = false;
        if (ambiguous != nullptr) *ambiguous = false;
        if (derivedResult != nullptr) *derivedResult = false;
        if (standardConversionRank != nullptr) *standardConversionRank = 0;
        if (selectedIdentity != nullptr) selectedIdentity->clear();
        if (sourceTypeName.empty() || dest.TypeName.empty()) return {};
        // A ranking caller may ask for `operator C*()` (or `operator D*()`, D derived from C) to C*.
        if (sourceTypeName == dest.TypeName
            && !(allowPointerToVoidStandardConversion && (dest.Pointer || dest.ElemPointer)))
            return {};
        const auto* selectedTemplate = receiver != nullptr
            ? CxxConversionTemplateSelectionFor(*receiver, dest, allowExplicit) : nullptr;
        if (selectedTemplate != nullptr
            && (selectedTemplate->isDeleted || selectedTemplate->access != cflat_cinterop::AccessPublic))
        {
            if (!allowExplicit) return {};
            if (selectedTemplate->isDeleted)
                LogError("member conversion function template of C++ class '"
                         + DisplayCxxClassName(sourceTypeName)
                         + "' is deleted (clang selected it for this conversion)");
            else
                LogError("member conversion function template of C++ class '"
                         + DisplayCxxClassName(sourceTypeName)
                         + "' is inaccessible (clang selected it for this conversion)");
        }
        const bool rvalueReceiver = receiver != nullptr && IsCxxObjectRvalue(*receiver);
        const bool constReceiver = receiver != nullptr
            && (receiver->TypeAndValue.IsConstObject() || receiver->TypeAndValue.CxxConstRef());
        auto conversionMemberRank = [&](const cflat_cinterop::RawCxxMember& member) {
            if (constReceiver && !member.isConst) return -1;
            if (!rvalueReceiver && member.refQualifier == cflat_cinterop::CxxRefQualifierRValue) return -1;
            if (rvalueReceiver && member.refQualifier == cflat_cinterop::CxxRefQualifierLValue
                && !(member.isConst && !member.isVolatile)) return -1;
            if (!rvalueReceiver) return member.isConst ? 1 : 0;
            return (member.refQualifier == cflat_cinterop::CxxRefQualifierRValue ? 0 : 1)
                + (member.isConst ? 2 : 0);
        };
        auto pointerConversionRank = [&](const TypeAndValue& from, const TypeAndValue& to,
                                         bool* derivedResult) {
            if (derivedResult != nullptr) *derivedResult = false;
            const int fromDepth = from.ValuePointerDepth();
            const int toDepth = to.ValuePointerDepth();
            if ((!from.Pointer && !from.ElemPointer) || (!to.Pointer && !to.ElemPointer)
                || fromDepth <= 0 || toDepth <= 0 || from.IsArrayView || to.IsArrayView
                || from.IsFunctionPointer || to.IsFunctionPointer
                || from.IsInterfacePointer || to.IsInterfacePointer
                || (from.IsCxxPointeeVolatile && !to.IsCxxPointeeVolatile))
                return -1;
            const uint32_t fromCv = from.PointeeConstMask();
            const uint32_t toCv = to.PointeeConstMask();
            auto qualificationRank = [&](int depth) {
                if ((fromCv & ~toCv) != 0) return -1;
                const uint32_t added = toCv & ~fromCv;
                for (int level = 0; level < depth; ++level)
                    if ((added & TypeAndValue::ConstBitAt(level)) != 0)
                    {
                        const uint32_t higher = TypeAndValue::ConstBitsBelow(depth)
                            & ~TypeAndValue::ConstBitsThrough(level);
                        if ((toCv & higher) != higher) return -1;
                    }
                return added == 0 ? 0 : 1;
            };
            const auto canonical = [this](const std::string& name) {
                return CanonicalPrimitiveTypeName(ResolveTypeAlias(name));
            };
            if (fromDepth == toDepth && canonical(from.TypeName) == canonical(to.TypeName))
            {
                const int rank = qualificationRank(fromDepth);
                // Adding the pointee's volatile is a qualification step too: an exact volatile result wins.
                if (rank == 0 && to.IsCxxPointeeVolatile && !from.IsCxxPointeeVolatile) return 1;
                return rank;
            }
            if (toDepth == 1 && canonical(to.TypeName) == "void")
            {
                const bool sourcePointeeConst =
                    (fromCv & TypeAndValue::ConstBitAt(fromDepth - 1)) != 0;
                const bool targetPointeeConst = (toCv & TypeAndValue::ConstBitAt(0)) != 0;
                if (sourcePointeeConst && !targetPointeeConst) return -1;
                // Adding const is a qualification conversion on top of the pointer conversion, so
                // `int*` -> `void*` beats `int*` -> `const void*` (clang [over.ics.rank]).
                return targetPointeeConst && !sourcePointeeConst ? 3 : 2;
            }
            if (fromDepth == 1 && toDepth == 1
                && IsCxxRecord(from.TypeName) && IsCxxRecord(to.TypeName)
                && IsCxxBaseOf(to.TypeName, from.TypeName))
            {
                if (qualificationRank(1) < 0) return -1;
                if (!allowNonzeroDerivedOffset)
                {
                    uint64_t baseOffset = 0;
                    bool inaccessible = false;
                    if (!FindCxxBaseOffset(from.TypeName, to.TypeName, baseOffset, inaccessible)
                        || inaccessible || baseOffset != 0)
                        return -1;
                }
                if (derivedResult != nullptr) *derivedResult = true;
                return 2;
            }
            return -1;
        };
        auto deletedConversionChosen = [&](const std::vector<cflat_cinterop::RawCxxMember>& members,
                                           const cflat_cinterop::RawCxxMember& deleted) {
            if (receiver == nullptr) return true;
            const int deletedRank = conversionMemberRank(deleted);
            if (deletedRank < 0) return false;
            for (const auto& m : members)
                if (!m.isDeleted && m.isConversion && m.name == deleted.name)
                {
                    const int r = conversionMemberRank(m);
                    if (r >= 0 && r < deletedRank) return false;
                }
            return true;
        };
        // Diagnose deleted pointer conversions before live overload selection.
        if (allowExplicit && selectedTemplate == nullptr && receiver != nullptr
            && IsCxxRecord(sourceTypeName)
            && (dest.ElemPointer || (dest.TypeName == "void" && dest.ValuePointerDepth() > 0))
            && !dest.IsArrayView && !dest.IsFunctionPointer && !dest.IsInterfacePointer
            && !dest.IsCxxRefToPointer && !dest.IsAlias && !dest.IsCxxRef())
            if (auto record = cxxRecordEntries_.find(sourceTypeName);
                record != cxxRecordEntries_.end())
            {
                auto samePointerTarget = [&](const TypeAndValue& returned) {
                    return returned.ValuePointerDepth() > 0
                        && returned.ValuePointerDepth() == dest.ValuePointerDepth()
                        && !returned.IsArrayView && !returned.IsFunctionPointer
                        && !returned.IsInterfacePointer && !returned.IsCxxRefToPointer
                        && !returned.IsAlias && !returned.IsCxxRef()
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(returned.TypeName))
                            == CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName));
                };
                auto* selfForDeletedPointer = const_cast<LLVMBackend*>(this);
                for (const auto& member : Pin(record->second.members))
                {
                    if (!member.isConversion || !member.isDeleted
                        || member.access != cflat_cinterop::AccessPublic)
                        continue;
                    TypeAndValue returned;
                    if (!selfForDeletedPointer->MapCTypeToTypeAndValue(member.retType, returned, true)
                        || !samePointerTarget(returned)
                        || !deletedConversionChosen(record->second.members, member))
                        continue;
                    const int deletedRank = conversionMemberRank(member);
                    const bool liveEquivalent = std::any_of(record->second.members.begin(),
                        record->second.members.end(), [&](const auto& candidate) {
                            if (!candidate.isConversion || candidate.isDeleted
                                || candidate.access != cflat_cinterop::AccessPublic)
                                return false;
                            const int liveRank = conversionMemberRank(candidate);
                            if (liveRank < 0 || liveRank > deletedRank) return false;
                            TypeAndValue liveReturn;
                            return selfForDeletedPointer->MapCTypeToTypeAndValue(
                                       candidate.retType, liveReturn, true)
                                && samePointerTarget(liveReturn)
                                && CxxSpellingPointeeConstMask(candidate.retType,
                                                               liveReturn.ValuePointerDepth())
                                    == CxxSpellingPointeeConstMask(member.retType,
                                                                  returned.ValuePointerDepth());
                        });
                    if (liveEquivalent) continue;
                    TypeAndValue displayTarget = dest;
                    displayTarget.ConstMask = 0;
                    displayTarget.IsCxxPointeeVolatile = false;
                    const std::string targetSpelling = SpellType(*this, displayTarget);
                    std::string sourceSpelling;
                    if (!CxxSpellingForCflatType(sourceTypeName, sourceSpelling))
                        sourceSpelling = DisplayCxxClassName(sourceTypeName);
                    LogError("member 'operator " + targetSpelling + "' of C++ class '"
                             + DisplayCxxClassName(sourceTypeName) + "' is deleted (clang: "
                             + "static_cast from '" + sourceSpelling + "' to '"
                             + targetSpelling + "' uses deleted function)");
                }
            }
        if (dest.TypeName == "void" && !dest.Pointer && !dest.ElemPointer) return {};
        auto hasConversionTemplate = [&](auto&& self, const std::string& type) -> bool {
            auto record = cxxRecordEntries_.find(type);
            if (record == cxxRecordEntries_.end()) return false;
            if (record->second.hasConversionTemplate) return true;
            for (const auto& base : record->second.bases)
                if (base.access == cflat_cinterop::AccessPublic)
                {
                    const std::string baseName = ResolveCxxBaseRecordName(base);
                    if (!baseName.empty() && self(self, baseName)) return true;
                }
            return false;
        };
        const bool enumReferenceDest = enumBackingTypes.count(dest.TypeName) != 0;
        /*
         * CXXCALL5: every overload under a picked operator name returns `referent` itself - for a
         * non-const `T&` ([dcl.init.ref] 5.1.2) as a mutable lvalue `T&`. No conversion reaches an
         * enum but its own, so an enum referent is held to the same type.
         */
        const auto resultsAre = [&](const std::string& op, const TypeAndValue& referent, bool mutableReference) {
            const auto overloads = op.empty() ? functionTable.end() : functionTable.find(op);
            if (overloads == functionTable.end()) return false;
            // A bare operator name is shared by every class: only this source's members count
            // (`fits`), the receiver's rank first, as in `usable`.
            const auto ownMember = [&](const auto& candidate) {
                return candidate.Parameters.size() == 1 && !candidate.Parameters[0].ElemPointer
                    && candidate.Parameters[0].TypeName == sourceTypeName;
            };
            const bool constObject = receiver != nullptr && (receiver->TypeAndValue.IsConstObject() || receiver->TypeAndValue.CxxConstRef());
            const bool anyNonConst = std::any_of(overloads->second.begin(), overloads->second.end(),
                                                 [&](const auto& candidate) { return ownMember(candidate) && !candidate.CxxConst; });
            bool any = false;
            return std::all_of(overloads->second.begin(), overloads->second.end(), [&](const auto& candidate) {
                       if (!ownMember(candidate)
                           || (constObject ? !candidate.CxxConst : anyNonConst && candidate.CxxConst))
                           return true;
                       any = true;
                       const TypeAndValue& result = candidate.ReturnType;
                       return (!mutableReference
                               || (result.IsCxxRef() && result.IsAlias && !result.IsRvalueRef
                                   && !result.CxxConstRef() && !result.IsCxxRefToPointer
                                   && result.CxxReferentLevel() == 0))
                           && !result.Pointer
                           && CanonicalPrimitiveTypeName(ResolveTypeAlias(result.TypeName))
                               == CanonicalPrimitiveTypeName(ResolveTypeAlias(referent.TypeName));
                   }) && any;
        };
        const bool mutableScalarReference = IsCxxScalarReferenceDest(dest, enumReferenceDest, false);
        if ((mutableScalarReference || IsCxxScalarReferenceDest(dest, enumReferenceDest, true))
            && IsCxxRecord(sourceTypeName))
            if (const TypeAndValue referent = ScalarArgumentReferent(dest); !referent.Pointer)
            {
                bool standard = false;
                const std::string op = CxxConversionOperatorTo(sourceTypeName, referent, allowExplicit, &standard,
                                                               ambiguous, ambiguousCandidates, receiver, derivedResult,
                                                               allowTemplateRequest, allowNonzeroDerivedOffset,
                                                               standardConversionRank);
                if (needsStandardConversion != nullptr) *needsStandardConversion = standard;
                if (!(mutableScalarReference || enumReferenceDest)) return op;
                if (!standard && resultsAre(op, referent, mutableScalarReference)) return op;
                // CXXCALL6: a conversion template deduces `operator T&()` from the referent; its
                // by-value wrapper above cannot bind a non-const `T&`, so ask clang for the lvalue.
                if (mutableScalarReference && allowTemplateRequest && receiver != nullptr
                    && hasConversionTemplate(hasConversionTemplate, sourceTypeName))
                {
                    std::string wrapperName;
                    std::string wrapperError;
                    if (const_cast<LLVMBackend*>(this)->RequestCxxConversionOperatorTemplate(
                            sourceTypeName, referent.TypeName,
                            receiver->TypeAndValue.IsConstObject() || receiver->TypeAndValue.CxxConstRef(), allowExplicit,
                            wrapperName, wrapperError, /*lvalueReference*/ true)
                        && resultsAre(wrapperName, referent, true))
                    {
                        if (needsStandardConversion != nullptr) *needsStandardConversion = false;
                        return wrapperName;
                    }
                }
                return {};
            }
        // `X&&` is pointer-shaped without IsAlias; it binds a reference result like `const X&`.
        const bool rvalueClassReferenceTarget = dest.IsRvalueRef && dest.Pointer && !dest.IsAlias
            && !dest.ElemPointer && !dest.IsCxxRefToPointer && IsCxxRecord(dest.TypeName);
        const bool classReferenceTarget = (dest.IsAlias && IsCxxRecord(dest.TypeName))
            || rvalueClassReferenceTarget;
        // [dcl.init.ref] 5: a reference-related source (X or derived) binds directly, never through
        // a conversion function, even when it declares one.
        if (classReferenceTarget && IsCxxRecord(sourceTypeName)
            && IsCxxBaseOf(dest.TypeName, sourceTypeName))
            return {};
        const bool classValueTarget = !dest.Pointer && !dest.IsAlias
            && IsCxxRecord(dest.TypeName);
        const bool ordinaryPointerTarget = (dest.Pointer || dest.ElemPointer)
            && !dest.IsArrayView && !dest.IsFunctionPointer && !dest.IsInterface
            && !dest.IsInterfacePointer && !dest.IsCxxRefToPointer
            && !dest.IsAlias && !dest.IsCxxRef() && !classReferenceTarget;
        if ((dest.ElemPointer && !ordinaryPointerTarget)
            || dest.IsArrayView || dest.IsInterface
            || dest.IsFunctionPointer)
            return {};
        // SPENUM3: a scoped enum target is admitted only inside a `<=>` probe (never arithmetic).
        const bool scopedEnumTarget = scopedEnumTargetOpen > 0 && !dest.Pointer
            && !dest.ElemPointer && !dest.IsAlias && IsScopedEnumTypeName(dest.TypeName);
        if (!dest.IsPrimitive() && !ordinaryPointerTarget && !dest.Pointer
            && !classReferenceTarget && !classValueTarget && !scopedEnumTarget)
            return {};
        if (IsPrimitiveTypeName(sourceTypeName)) return {};
        // A CFlat-native `operator T` is EXPLICIT-only by ruling (Test/errors/err_operator_
        // conversion.cb pins it), so only an imported C++ record converts implicitly - there
        // `explicit` is spelled in the source and travels on the member.
        if (!allowExplicit && !IsCxxRecord(sourceTypeName)) return {};

        auto* self = const_cast<LLVMBackend*>(this);
        self->EnsureCxxConversionOperatorsProjected(sourceTypeName);
        const CxxClassInfo* info = GetCxxClassInfo(sourceTypeName);
        const bool boolTarget = dest.IsPrimitive() && !ordinaryPointerTarget
            && CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName)) == "bool";
        const bool deletedCheckReceiverConst = receiver != nullptr
            && (receiver->TypeAndValue.IsConstObject() || receiver->TypeAndValue.CxxConstRef());
        const bool deletedCheckReceiverRvalue = receiver != nullptr && IsCxxObjectRvalue(*receiver);
        if (allowExplicit && boolTarget && receiver != nullptr
            && !deletedCheckReceiverConst && deletedCheckReceiverRvalue)
            if (auto record = cxxRecordEntries_.find(sourceTypeName);
                record != cxxRecordEntries_.end() && !record->second.hasConversionTemplate
                && record->second.bases.empty())
            {
                size_t conversionCount = 0;
                bool hasOnlyDeletedLvalueBoolConversion = false;
                for (const auto& member : Pin(record->second.members))
                {
                    if (!member.isConversion) continue;
                    ++conversionCount;
                    TypeAndValue result;
                    if (member.isDeleted
                        && member.refQualifier == cflat_cinterop::CxxRefQualifierLValue
                        && !(member.isConst && !member.isVolatile)
                        && self->MapCTypeToTypeAndValue(member.retType, result, true)
                        && !result.Pointer
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(result.TypeName)) == "bool")
                        hasOnlyDeletedLvalueBoolConversion = true;
                }
                if (conversionCount == 1 && hasOnlyDeletedLvalueBoolConversion)
                    LogError("C++ member 'operator bool' is &-qualified and cannot be called on an rvalue receiver");
            }
        if (allowExplicit && selectedTemplate == nullptr)
            if (auto record = cxxRecordEntries_.find(sourceTypeName);
                record != cxxRecordEntries_.end())
                for (const auto& member : Pin(record->second.members))
                    if (member.isDeleted && member.name == "operator " + dest.TypeName
                        && deletedConversionChosen(record->second.members, member))
                    {
                        std::string sourceSpelling;
                        if (!CxxSpellingForCflatType(sourceTypeName, sourceSpelling))
                            sourceSpelling = DisplayCxxClassName(sourceTypeName);
                        LogError("member 'operator " + dest.TypeName + "' of C++ class '"
                                 + DisplayCxxClassName(sourceTypeName) + "' is deleted (clang: "
                                 + "static_cast from '" + sourceSpelling + "' to '"
                                 + dest.TypeName + "' uses deleted function)");
                    }
        // A class-reference target takes the same conversion-name lookup and explicit filter
        // as every other target (usable below), so only real conversion operators bind.
        // A conversion operator is published either under the bare name or, when the bare name
        // is taken by a free conversion, under "<Type>.operator <spelling>".
        auto candidateNames = [&](const std::string& spelling) {
            if (classReferenceTarget)
            {
                // A reference result is projected in pointer shape ("operator T*"), see
                // EnsureCxxConversionOperatorsProjected.
                const std::string cflatSpelling =
                    SpellType(*this, TypeAndValue{ .TypeName = spelling, .Pointer = true });
                std::vector<std::string> result{ "operator " + cflatSpelling,
                                                 sourceTypeName + ".operator " + cflatSpelling };
                // Reference conversion operators of PUBLIC bases are inherited ([class.conv.fct]);
                // a non-public base's operator is inaccessible and never listed.
                std::set<std::string> visitedRecords;
                auto collect = [&](auto&& again, const std::string& recordName) -> void {
                    if (!visitedRecords.insert(recordName).second) return;
                    auto record = cxxRecordEntries_.find(recordName);
                    if (record == cxxRecordEntries_.end()) return;
                    for (const auto& member : Pin(record->second.members))
                    {
                        if (!member.isConversion
                            || (member.isExplicit && !allowExplicit && recordName != sourceTypeName))
                            continue;
                        TypeAndValue ret;
                        if (!self->MapCTypeToTypeAndValue(member.retType, ret, true)
                            || member.retType.find('&') == std::string::npos
                            || !IsCxxRecord(ret.TypeName)
                            || (ret.TypeName != spelling
                                && !IsCxxBaseOf(spelling, ret.TypeName)))
                            continue;
                        result.push_back(member.name);
                        if (recordName != sourceTypeName)
                        {
                            result.push_back(recordName + "." + member.name);
                            result.push_back(CxxConstTwinName(member.name));
                        }
                    }
                    const std::vector<cflat_cinterop::RawCxxBase> bases = record->second.bases;
                    for (const auto& base : bases)
                        if (base.access == cflat_cinterop::AccessPublic)
                        {
                            const std::string baseName = ResolveCxxBaseRecordName(base);
                            if (!baseName.empty()) again(again, baseName);
                        }
                };
                collect(collect, sourceTypeName);
                return result;
            }
            TypeAndValue targetType;
            targetType.TypeName = spelling;
            targetType.Pointer = dest.Pointer || dest.ElemPointer;
            targetType.ElemPointer = dest.ElemPointer;
            targetType.PointerDepth = dest.PointerDepth;
            targetType.ConstMask = dest.ConstMask;
            targetType.IsCxxPointeeVolatile = dest.IsCxxPointeeVolatile;
            const std::string cflatSpelling = ordinaryPointerTarget
                ? SpellType(*this, targetType)
                : CanonicalPrimitiveTypeName(ResolveTypeAlias(spelling));
            std::vector<std::string> result{ "operator " + cflatSpelling,
                                             sourceTypeName + ".operator " + cflatSpelling };
            // A cast reaches an explicit operator registered apart from its implicit twin first.
            if (allowExplicit && ordinaryPointerTarget)
                result.insert(result.begin(), { "__cflat_explicit_operator " + cflatSpelling,
                    sourceTypeName + ".__cflat_explicit_operator " + cflatSpelling });
            if (!dest.Pointer && !dest.ElemPointer && !classReferenceTarget)
            {
                TypeAndValue refTarget = targetType;
                refTarget.Pointer = true;
                refTarget.IsAlias = true;
                const std::string refSpelling = SpellType(*this, refTarget);
                result.push_back("operator " + refSpelling);
                result.push_back(sourceTypeName + ".operator " + refSpelling);
            }
            if (auto record = cxxRecordEntries_.find(sourceTypeName);
                record != cxxRecordEntries_.end())
                for (const auto& member : Pin(record->second.members))
                {
                    if (!member.isConversion) continue;
                    TypeAndValue ret;
                    if (!self->MapCTypeToTypeAndValue(member.retType, ret, true)) continue;
                    const bool derivedPointerReturn = ordinaryPointerTarget
                        && (ret.Pointer || ret.ElemPointer)
                        && IsCxxRecord(sourceTypeName) && IsCxxRecord(ret.TypeName)
                        && ret.ValuePointerDepth() == 1
                        && dest.ValuePointerDepth() == 1
                        && IsCxxRecord(dest.TypeName)
                        && ret.TypeName != dest.TypeName
                        && IsCxxBaseOf(dest.TypeName, ret.TypeName);
                    const bool standardPointerReturn = ordinaryPointerTarget
                        && pointerConversionRank(ret, dest, nullptr) >= 0;
                    if (!standardPointerReturn && !derivedPointerReturn
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(ret.TypeName))
                            != CanonicalPrimitiveTypeName(ResolveTypeAlias(spelling))) continue;
                    const bool referenceResult = member.retType.find('&') != std::string::npos;
                    const bool shapeMatches = classReferenceTarget
                        ? (ret.Pointer || ret.ElemPointer) && referenceResult
                        : ordinaryPointerTarget ? (ret.Pointer || ret.ElemPointer) && !referenceResult
                        : dest.Pointer ? ret.Pointer && !referenceResult
                        : !ret.Pointer || referenceResult;
                    if (!shapeMatches) continue;
                    if (standardPointerReturn && allowPointerToVoidStandardConversion
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(spelling)) == "void"
                        && dest.ValuePointerDepth() == 1)
                    {
                        const std::string pointerSpelling = SpellType(*this, ret);
                        result.push_back("operator " + pointerSpelling);
                        result.push_back(sourceTypeName + ".operator " + pointerSpelling);
                    }
                    if (derivedPointerReturn)
                    {
                        const std::string derivedSpelling = SpellType(*this,
                            TypeAndValue{ .TypeName = ret.TypeName, .Pointer = true });
                        result.push_back("operator " + derivedSpelling);
                        result.push_back(sourceTypeName + ".operator " + derivedSpelling);
                    }
                    result.push_back(member.name);
                    result.push_back(sourceTypeName + "." + member.name);
                    // A const member registers under its const twin name; a const receiver
                    // reaches it only through this name (listed last: non-const wins otherwise).
                    result.push_back(CxxConstTwinName(member.name));
                }
            // An INHERITED pair has no own member here, but its const twin is cloned onto this
            // class under the bare spelling; list it unconditionally (a miss costs one lookup).
            result.push_back(CxxConstTwinName("operator " + cflatSpelling));
            return result;
        };

        // clang ranks the implicit object parameter BEFORE the return conversion. A const
        // receiver binds only const member conversions; a non-const one prefers a non-const
        // member (rank 0) over a const one (rank 1). CFlat-native sources have no receiver cv.
        const bool receiverKnown = receiver != nullptr && IsCxxRecord(sourceTypeName);
        const bool receiverConst = receiverKnown
            && (receiver->TypeAndValue.IsConstObject() || receiver->TypeAndValue.CxxConstRef());
        // The implicit object's value category selects the && / & / const& overloads ([over.match.funcs]).
        const bool receiverRvalue = receiverKnown && IsCxxObjectRvalue(*receiver);
        // Class-by-value template conversions are resolved by clang on demand. Keep the older
        // non-template class-value conversion boundary unchanged.
        if (classValueTarget && !hasConversionTemplate(hasConversionTemplate, sourceTypeName))
            return {};
        auto requestTemplateConversion = [&]() -> std::string {
            if (!receiverKnown || !hasConversionTemplate(hasConversionTemplate, sourceTypeName))
                return {};
            // A volatile pointee cannot be spelled on this route (TypeAndValue carries no volatile
            // target); refuse like master instead of requesting the non-volatile specialization.
            if (dest.Pointer && dest.IsCxxPointeeVolatile) return {};
            // A plain pointer target asks clang for T* (the wrapper returns the pointer), never the
            // pointee. Class references (IsAlias) are pointer-shaped too and keep the referent spelling.
            std::string targetName = dest.TypeName;
            if (dest.Pointer && !dest.IsAlias && !dest.IsRvalueRef && !dest.IsCxxRefToPointer
                && dest.ValuePointerDepth() == 1 && !dest.IsFunctionPointer && !dest.IsArrayView
                && !dest.IsInterfacePointer && !dest.ElemPointer)
                targetName += "*";
            // A const pointee is part of the requested target: `const int*` asks for `operator const int*()`.
            if (dest.Pointer && (dest.ConstMask & TypeAndValue::ConstBitAt(0)) != 0 && targetName != dest.TypeName)
                targetName = "const " + targetName;
            std::string wrapperName;
            std::string wrapperError;
            if (self->RequestCxxConversionOperatorTemplate(sourceTypeName, targetName,
                    receiverConst, allowExplicit, wrapperName, wrapperError))
                return wrapperName;
            return {};
        };
        // CXXCALL4: set only by the enum / pointer result scan of the standard-conversion fallback.
        bool enumOrPointerResultScan = false;
        // One candidate's return type; false when its shape cannot reach dest.
        auto fits = [&](const auto& candidate, std::string& returnTypeName, int* pointerRank) {
                if (pointerRank != nullptr) *pointerRank = 0;
                if (candidate.Parameters.size() != 1) return false;
                const auto& p = candidate.Parameters[0];
                // A C++ member conversion carries a 'this' receiver, so a registered C++ record
                // accepts the pointer shape; the call path adjusts the receiver.
                if ((p.Pointer && !IsCxxRecord(sourceTypeName)) || p.ElemPointer
                    || p.TypeName != sourceTypeName)
                    return false;
                const auto& ret = candidate.ReturnType;
                if (enumOrPointerResultScan)
                {
                    if (dest.Pointer || ret.ElemPointer || ret.IsArrayView || ret.IsFunctionPointer)
                        return false;
                    // An unscoped enum (or `const E&`) result promotes / converts to an arithmetic
                    // dest; an enum dest is not arithmetic (IsPrimitive holds through its backing).
                    const bool enumResult = !ret.IsCxxRefToPointer && !ret.IsScopedEnum
                        && (!ret.Pointer || ret.IsAlias || ret.IsCxxRef())
                        && enumBackingTypes.count(ret.TypeName) != 0 && !IsScopedEnumTypeName(ret.TypeName)
                        && dest.IsPrimitive() && dest.Rare.get().EnumBacking.empty()
                        && enumBackingTypes.count(dest.TypeName) == 0
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName)) != "bool";
                    // A data-pointer (or `T* const&`) result reaches bool by the boolean conversion.
                    const bool pointerResult = (ret.IsCxxRefToPointer || (ret.Pointer && !ret.IsAlias
                                                                         && !ret.IsCxxRef()))
                        && CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName)) == "bool";
                    if (!enumResult && !pointerResult) return false;
                    returnTypeName = enumResult ? ret.TypeName : SpellType(*this, ret);
                    return true;
                }
                if (classReferenceTarget)
                {
                    // A const referent (`operator const X&`) never binds a mutable X& or X&&.
                    if (ret.CxxConstRef() && !dest.CxxConstRef()) return false;
                    // [dcl.init.ref]: `X&&` binds only an xvalue result, a mutable `X&` only an
                    // lvalue one; `const X&` binds either.
                    const bool lvalueResult = ret.IsAlias && !ret.IsRvalueRef;
                    const bool xvalueResult = ret.IsRvalueRef && ret.Pointer && !ret.IsAlias;
                    if (dest.IsCxxPointeeVolatile && !dest.IsRvalueRef && xvalueResult) return false;
                    const bool resultBinds = rvalueClassReferenceTarget ? xvalueResult
                        : dest.CxxConstRef() ? lvalueResult || xvalueResult : lvalueResult;
                    if (!resultBinds || ret.ElemPointer) return false;
                    if (ret.TypeName == dest.TypeName)
                    {
                        returnTypeName = ret.TypeName;
                        return true;
                    }
                    if (IsCxxRecord(ret.TypeName)
                        && IsCxxRecord(dest.TypeName) && ret.TypeName != dest.TypeName
                        && IsCxxBaseOf(dest.TypeName, ret.TypeName))
                    {
                        returnTypeName = ret.TypeName;
                        return true;
                    }
                    return false;
                }
                if (classValueTarget)
                {
                    if (!ret.Pointer && ret.TypeName == dest.TypeName)
                    {
                        returnTypeName = ret.TypeName;
                        return true;
                    }
                    return false;
                }
                if (ordinaryPointerTarget)
                {
                    const int rank = pointerConversionRank(ret, dest, nullptr);
                    if (rank < 0) return false;
                    returnTypeName = ret.TypeName;
                    if (pointerRank != nullptr) *pointerRank = rank;
                    return true;
                }
                bool referenceResult = ret.IsAlias;
                if (candidate.IsCxx)
                    if (auto signatures = cxxFunctionSignatures_.find(candidate.SourceName);
                        signatures != cxxFunctionSignatures_.end())
                        for (const auto& raw : signatures->second)
                            if (raw.linkageName == candidate.UniqueName)
                                referenceResult = raw.retSpelling.find('&') != std::string::npos;
                const bool scalarReference = !dest.Pointer && ret.Pointer && referenceResult
                    && CanonicalPrimitiveTypeName(ResolveTypeAlias(ret.TypeName))
                        == CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName));
                if ((!scalarReference && ret.Pointer != dest.Pointer) || ret.ElemPointer
                    || ret.IsArrayView || (!dest.Pointer && !scalarReference && !ret.IsPrimitive()))
                    return false;
                // CXXCALL6: no implicit conversion reaches a C/C++ enum ([conv.integral] 1 needs a cast),
                // so it takes only a result of that enum itself; a CFlat enum keeps int -> enum.
                if (!dest.Pointer && importedEnumTypes_.count(dest.TypeName) != 0
                    && ResolveEnumTypeName(ret.TypeName) != dest.TypeName)
                    return false;
                const bool derivedPointerReturn = dest.Pointer && !ret.ElemPointer
                    && IsCxxRecord(sourceTypeName) && IsCxxRecord(ret.TypeName)
                    && IsCxxRecord(dest.TypeName)
                    && ret.TypeName != dest.TypeName && IsCxxBaseOf(dest.TypeName, ret.TypeName);
                if (dest.Pointer && !derivedPointerReturn
                    && CanonicalPrimitiveTypeName(ResolveTypeAlias(ret.TypeName))
                        != CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName))) return false;
                // A const pointee from `operator const T*()` never reaches a mutable T* parameter.
                if (dest.Pointer && IsCxxRecord(sourceTypeName)
                    && CxxRecordPointeeConstRelation(ret, dest) == CxxPointeeConstRelation::Drops)
                    return false;
                returnTypeName = ret.TypeName;
                return true;
        };
        // [over.ics.rank] 3.2.3 is pairwise: a `&` member loses an rvalue receiver only to a `&&`
        // member viable for this target: it fits, or its scalar result converts to the scalar dest
        // (`operator double() const&&` reaches an int parameter; `operator void*() &&` does not).
        auto rvalueMemberViable = [&]() {
            auto scalarToDest = [&](const TypeAndValue& ret) {
                return ret.IsPrimitive() && !ret.Pointer && ret.TypeName != "void"
                    && dest.IsPrimitive() && !dest.Pointer && dest.TypeName != "void";
            };
            // Names of the dest itself, then every scalar spelling (a `double() &&` reaches an int dest).
            std::vector<std::string> names = candidateNames(dest.TypeName);
            for (const std::string& spelling : ScalarConversionSpellings())
            {
                const auto more = candidateNames(spelling);
                names.insert(names.end(), more.begin(), more.end());
            }
            // In a cast the explicit twin of an implicit operator competes too (spelled as in the exact-match loop).
            if (allowExplicit && dest.IsPrimitive() && !dest.Pointer && !classReferenceTarget)
            {
                const std::string spelled = CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName));
                names.push_back("__cflat_explicit_operator " + spelled);
                names.push_back(sourceTypeName + ".__cflat_explicit_operator " + spelled);
            }
            for (const std::string& name : names)
            {
                // An explicit `&&` conversion is no implicit competitor (same filter as usable()).
                const size_t qualifier = name.find(".operator ");
                const bool explicitConversion = name.find("__cflat_explicit_operator ") != std::string::npos
                    || (info != nullptr
                        && info->explicitConversions.count(qualifier == std::string::npos
                            ? name : name.substr(qualifier + 1)) != 0);
                if (explicitConversion && !allowExplicit) continue;
                auto found = functionTable.find(name);
                if (found == functionTable.end()) continue;
                for (const auto& candidate : found->second)
                {
                    if (candidate.IsDeleted
                        || candidate.CxxRefQualifier != cflat_cinterop::CxxRefQualifierRValue)
                        continue;
                    if (receiverConst && !candidate.CxxConst) continue;
                    // Bare spellings are shared across classes: only this source's own member counts.
                    if (candidate.Parameters.size() != 1 || candidate.Parameters[0].TypeName != sourceTypeName)
                        continue;
                    std::string ignored;
                    // In a cast an explicit `&&` member competes only when it yields the target itself
                    // (fits() admits a narrowing cast, `long() &&` for `(int)`).
                    if (explicitConversion)
                    {
                        if (fits(candidate, ignored, nullptr) && !candidate.ReturnType.Pointer && !dest.Pointer
                            && CanonicalPrimitiveTypeName(ResolveTypeAlias(candidate.ReturnType.TypeName))
                                == CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName)))
                            return true;
                        continue;
                    }
                    if (fits(candidate, ignored, nullptr) || scalarToDest(candidate.ReturnType)) return true;
                }
            }
            return false;
        };
        // Set by usable(): a second member of the set reaching the dest by an equally ranked
        // qualification from a different pointee cv (clang: indistinguishable, ambiguous).
        std::string usableTieIdentity, usableTieName, usableBestName;
        auto conversionDisplay = [&](const TypeAndValue& result) {
            std::string spelled;
            return "operator " + (CxxPointerTypeSpelling(result, spelled) ? spelled : SpellType(*this, result));
        };
        auto usable = [&](const std::string& opName, std::string& returnTypeName,
                          int* receiverRank, bool* addsConst, int* pointerRank,
                          std::string* candidateIdentity) {
            usableTieIdentity.clear();
            // "<Type>.operator <spelling>" keeps its spelling, which may hold dots ("t104.X").
            const size_t qualifier = opName.find(".operator ");
            if (info != nullptr && !allowExplicit
                && info->explicitConversions.count(qualifier == std::string::npos
                        ? opName : opName.substr(qualifier + 1)) != 0)
                return false;
            auto it = functionTable.find(opName);
            if (it == functionTable.end()) return false;
            bool found = false;
            int bestRank = 2;
            int bestPointerRank = std::numeric_limits<int>::max();
            bool bestAddsConst = false;
            std::string bestIdentity;
            int bestPointeeCv = 0;
            auto pointeeCv = [](const TypeAndValue& type) {
                return ((type.ConstMask & TypeAndValue::ConstBitAt(0)) != 0 ? 1 : 0)
                    | (type.IsCxxPointeeVolatile ? 2 : 0);
            };
            for (const auto& candidate : it->second)
            {
                std::string name;
                int candidatePointerRank = 0;
                if (!fits(candidate, name, &candidatePointerRank)) continue;
                int rank = 0;
                if (receiverKnown)
                {
                    // A `&` member never binds an rvalue receiver, a `&&` member never an lvalue one.
                    if (!CxxImplicitObjectRefBinds(receiverRvalue, candidate)) continue;
                    const bool thisConst = candidate.CxxConst;
                    if (receiverConst && !thisConst) continue;
                    rank = !receiverConst && thisConst ? 1 : 0;
                    // [over.ics.rank] 3.2.3: `&&` beats `&` on an rvalue only between two ref-qualified
                    // members; a member with no ref-qualifier ranks by cv alone against either.
                    if (receiverRvalue && candidate.CxxRefQualifier == cflat_cinterop::CxxRefQualifierLValue
                        && rvalueMemberViable())
                        rank += 2;
                }
                if (found && ordinaryPointerTarget && rank == bestRank && candidatePointerRank == 1
                    && bestPointerRank == 1 && pointeeCv(candidate.ReturnType) != bestPointeeCv)
                {
                    usableTieIdentity = candidate.UniqueName.empty() ? opName + "#tie" : candidate.UniqueName;
                    usableTieName = conversionDisplay(candidate.ReturnType);
                }
                if (!found || rank < bestRank
                    || (rank == bestRank && candidatePointerRank < bestPointerRank))
                {
                    found = true;
                    bestRank = rank;
                    bestPointerRank = candidatePointerRank;
                    bestPointeeCv = pointeeCv(candidate.ReturnType);
                    usableTieIdentity.clear();
                    usableBestName = conversionDisplay(candidate.ReturnType);
                    returnTypeName = name;
                    bestIdentity = candidate.UniqueName.empty() ? opName : candidate.UniqueName;
                    // The result's const-adding qualification is the second standard conversion.
                    bestAddsConst = dest.Pointer && IsCxxRecord(sourceTypeName)
                        && CxxRecordPointeeConstRelation(candidate.ReturnType, dest)
                            == CxxPointeeConstRelation::Adds;
                }
                if (bestRank == 0 && bestPointerRank == 0) break;
            }
            if (found && receiverRank != nullptr) *receiverRank = bestRank;
            if (found && addsConst != nullptr) *addsConst = bestAddsConst;
            if (found && pointerRank != nullptr) *pointerRank = bestPointerRank;
            if (found && candidateIdentity != nullptr) *candidateIdentity = bestIdentity;
            return found;
        };

        // Built-in spellings of ONE C++ type (i32 = int, i16 = short, uint = u32) are the same type.
        auto canonical = [this](const std::string& name) {
            return CanonicalPrimitiveTypeName(ResolveTypeAlias(name));
        };
        const std::string resolvedDestType = canonical(dest.TypeName);
        // Exactness is CFlat type identity after alias resolution, not LLVM representation.
        std::string returnTypeName;
        int exactReceiverRank = 0;
        std::string exactName;
        // (conversion name, result class) of every derived-class result usable here.
        std::vector<std::pair<std::string, std::string>> derivedCandidates;
        std::vector<int> derivedReceiverRanks;
        bool exactAddsConst = false;
        struct PointerCandidate
        {
            std::string identity;
            std::string name;
            std::string returnTypeName;
            int receiverRank;
            int pointerRank;
            bool derived;
            std::string display;    // the conversion as clang spells it, for an ambiguity report
        };
        std::vector<PointerCandidate> pointerCandidates;
        // A cast is direct-initialization ([expr.cast] 4): an explicit conversion competes beside its
        // implicit twin. Registration spells the explicit one "__cflat_explicit_<name>" (CRecords), so
        // list it last; a tie keeps the implicit name.
        std::vector<std::string> exactNames = candidateNames(dest.TypeName);
        if (allowExplicit && dest.IsPrimitive() && !dest.Pointer && !classReferenceTarget)
        {
            const std::string spelled = CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName));
            exactNames.push_back("__cflat_explicit_operator " + spelled);
            exactNames.push_back(sourceTypeName + ".__cflat_explicit_operator " + spelled);
        }
        for (const std::string& name : exactNames)
        {
            bool addsConst = false;
            int receiverRankOfName = 0;
            int pointerRankOfName = 0;
            std::string candidateIdentity;
            if (usable(name, returnTypeName, &receiverRankOfName, &addsConst,
                       &pointerRankOfName, &candidateIdentity))
            {
                if (ordinaryPointerTarget)
                {
                    const bool derived = pointerRankOfName == 2
                        && IsCxxRecord(returnTypeName) && IsCxxRecord(dest.TypeName)
                        && IsCxxBaseOf(dest.TypeName, returnTypeName);
                    const auto found = std::find_if(pointerCandidates.begin(), pointerCandidates.end(),
                        [&](const auto& candidate) { return candidate.identity == candidateIdentity; });
                    if (found == pointerCandidates.end())
                        pointerCandidates.push_back({ candidateIdentity, name, returnTypeName,
                            receiverRankOfName, pointerRankOfName, derived });
                    else if (receiverRankOfName < found->receiverRank
                             || (receiverRankOfName == found->receiverRank
                                 && pointerRankOfName < found->pointerRank))
                        *found = { candidateIdentity, name, returnTypeName,
                            receiverRankOfName, pointerRankOfName, derived };
                    if (!usableTieIdentity.empty()
                        && std::none_of(pointerCandidates.begin(), pointerCandidates.end(),
                            [&](const auto& candidate) { return candidate.identity == usableTieIdentity; }))
                    {
                        for (auto& candidate : pointerCandidates)
                            if (candidate.identity == candidateIdentity) candidate.display = usableBestName;
                        pointerCandidates.push_back({ usableTieIdentity, usableTieName, returnTypeName,
                            receiverRankOfName, pointerRankOfName, derived, usableTieName });
                    }
                    continue;
                }
                if (classReferenceTarget && canonical(returnTypeName) == resolvedDestType)
                    return name;
                if (canonical(returnTypeName) == resolvedDestType)
                {
                    // The implicit object ranks first: the lowest receiver rank wins, a tie keeps the first.
                    if (exactName.empty() || receiverRankOfName < exactReceiverRank)
                    {
                        exactName = name;
                        exactAddsConst = addsConst;
                        exactReceiverRank = receiverRankOfName;
                    }
                    continue;
                }
                // Only a qualification conversion may follow an explicit operator, never derived-to-base.
                const size_t opQualifier = name.find(".operator ");
                const bool explicitOperator = name.find("__cflat_explicit_") != std::string::npos
                    || (info != nullptr && info->explicitConversions.count(
                            opQualifier == std::string::npos ? name : name.substr(opQualifier + 1)) != 0);
                const bool derivedClassResult = (dest.Pointer || classReferenceTarget)
                    && IsCxxRecord(returnTypeName) && IsCxxRecord(dest.TypeName)
                    && returnTypeName != dest.TypeName
                    && IsCxxBaseOf(dest.TypeName, returnTypeName);
                if (derivedClassResult && !explicitOperator)
                {
                    if (!allowNonzeroDerivedOffset)
                    {
                        uint64_t baseOffset = 0;
                        bool inaccessible = false;
                        if (!FindCxxBaseOffset(returnTypeName, dest.TypeName,
                                               baseOffset, inaccessible)
                            || inaccessible || baseOffset != 0)
                            continue;
                    }
                    derivedCandidates.emplace_back(name, returnTypeName);
                    derivedReceiverRanks.push_back(receiverRankOfName);
                }
            }
        }
        if (!pointerCandidates.empty())
        {
            const int bestReceiver = std::min_element(pointerCandidates.begin(), pointerCandidates.end(),
                [](const auto& a, const auto& b) { return a.receiverRank < b.receiverRank; })->receiverRank;
            std::erase_if(pointerCandidates, [bestReceiver](const auto& candidate) {
                return candidate.receiverRank != bestReceiver;
            });
            const int bestPointerRank = std::min_element(pointerCandidates.begin(), pointerCandidates.end(),
                [](const auto& a, const auto& b) { return a.pointerRank < b.pointerRank; })->pointerRank;
            std::erase_if(pointerCandidates, [bestPointerRank](const auto& candidate) {
                return candidate.pointerRank != bestPointerRank;
            });
            if (pointerCandidates.size() > 1
                && std::all_of(pointerCandidates.begin(), pointerCandidates.end(),
                    [](const auto& candidate) { return candidate.derived; }))
            {
                const auto baseMost = std::find_if(pointerCandidates.begin(), pointerCandidates.end(),
                    [&](const auto& candidate) {
                        return std::all_of(pointerCandidates.begin(), pointerCandidates.end(),
                            [&](const auto& other) {
                                return other.returnTypeName == candidate.returnTypeName
                                    || IsCxxBaseOf(candidate.returnTypeName, other.returnTypeName);
                            });
                    });
                if (baseMost != pointerCandidates.end())
                {
                    PointerCandidate selected = *baseMost;
                    pointerCandidates.assign(1, std::move(selected));
                }
            }
            if (pointerCandidates.size() > 1)
            {
                if (ambiguous != nullptr) *ambiguous = true;
                if (ambiguousCandidates != nullptr)
                    for (const auto& candidate : pointerCandidates)
                        ambiguousCandidates->push_back(candidate.display.empty() ? candidate.name
                                                                                 : candidate.display);
                return {};
            }
            const auto& chosen = pointerCandidates.front();
            if (selectedIdentity != nullptr) *selectedIdentity = chosen.identity;
            if (chosen.pointerRank > 0)
            {
                if (needsStandardConversion != nullptr) *needsStandardConversion = true;
                if (standardConversionRank != nullptr)
                    *standardConversionRank = chosen.pointerRank;
            }
            if (derivedResult != nullptr) *derivedResult = chosen.derived;
            return chosen.name;
        }
        // CVTIE: the implicit object ranks before the result's conversion ([over.match.best] 2.1 then 2.2).
        int bestDerivedReceiver = std::numeric_limits<int>::max();
        for (int rank : derivedReceiverRanks) bestDerivedReceiver = std::min(bestDerivedReceiver, rank);
        const bool exactLosesOnReceiver = !exactName.empty() && bestDerivedReceiver < exactReceiverRank;
        if (!derivedCandidates.empty())
        {
            std::vector<std::pair<std::string, std::string>> bestReceiver;
            for (size_t i = 0; i < derivedCandidates.size(); ++i)
                if (derivedReceiverRanks[i] == bestDerivedReceiver)
                    bestReceiver.push_back(derivedCandidates[i]);
            derivedCandidates = std::move(bestReceiver);
        }
        if (!exactName.empty() && !exactLosesOnReceiver
            && (exactReceiverRank == 0 || classReferenceTarget || dest.Pointer))
        {
            // `operator T*()` beats `operator const T*()` on a mutable T* parameter (clang
            // ranks the identity second conversion above a qualification adjustment).
            if (needsStandardConversion != nullptr && exactAddsConst)
                *needsStandardConversion = true;
            return exactName;
        }

        // Conversion-function templates are target-deduced by clang. The raw member table has
        // only a presence bit for them, so ask clang lazily when no exact projected candidate
        // settled this destination.
        if (allowTemplateRequest)
        {
            if (std::string templateName = requestTemplateConversion(); !templateName.empty())
                return templateName;
        }

        if (classValueTarget) return exactName;
        // Derived-class results: the class that is a base of every other one wins (clang's
        // better conversion); unrelated classes are ambiguous, never taken first.
        if ((dest.Pointer || classReferenceTarget) && !derivedCandidates.empty())
        {
            if (derivedResult != nullptr) *derivedResult = true;
            const std::pair<std::string, std::string>* chosen = nullptr;
            for (const auto& candidate : derivedCandidates)
            {
                bool baseOfAll = true;
                for (const auto& other : derivedCandidates)
                    if (other.second != candidate.second
                        && !IsCxxBaseOf(candidate.second, other.second))
                    {
                        baseOfAll = false;
                        break;
                    }
                if (baseOfAll)
                {
                    chosen = &candidate;
                    break;
                }
            }
            if (chosen == nullptr)
            {
                if (ambiguous != nullptr) *ambiguous = true;
                if (ambiguousCandidates != nullptr)
                    for (const auto& candidate : derivedCandidates)
                        ambiguousCandidates->push_back(candidate.first);
                return {};
            }
            if (needsStandardConversion != nullptr) *needsStandardConversion = true;
            return chosen->first;
        }
        // Pointer conversions are exact here. Their standard pointer conversions need a richer
        // ranking than the scalar conversion table below, so do not treat them as scalar casts.
        if (ordinaryPointerTarget) return {};

        /*
         * No exact operator: ONE standard conversion may sit on top of the user-defined one.
         * Every conversion function that can reach `dest` that way is an equally ranked
         * candidate, so TWO of them is an ambiguity (clang rejects `double d = bt;` when the
         * class declares both `operator int` and `operator bool`) - collect, never take first.
         */
        if (info == nullptr) return exactName;
        struct StandardViable { std::string name; int rank; int receiverRank; std::string resultTypeName; };
        std::vector<StandardViable> viable;
        std::set<std::string> tried;
        for (const std::string& spelling : ScalarConversionSpellings())
        {
            if (ResolveTypeAlias(spelling) == ResolveTypeAlias(dest.TypeName)) continue;
            for (const std::string& name : candidateNames(spelling))
            {
                if (!tried.insert(name).second) continue;
                int candidateReceiverRank = 0;
                if (!usable(name, returnTypeName, &candidateReceiverRank,
                            nullptr, nullptr, nullptr)) continue;
                // Explicit conversion functions cannot supply an intermediate scalar for a cast.
                const size_t qualifier = name.find(".operator ");
                if (info->explicitConversions.count(qualifier == std::string::npos
                        ? name : name.substr(qualifier + 1)) != 0)
                    continue;
                const std::string resolvedReturnType = canonical(returnTypeName);
                const int rank = CxxStandardScalarConversionRank(resolvedReturnType, resolvedDestType);
                viable.push_back({ name, rank, candidateReceiverRank, returnTypeName });
                break;   // the two spellings of ONE operator are the same candidate
            }
        }
        // CXXCALL4: an unscoped enum result promotes (to its promotion type) or converts; a pointer
        // result converts to bool. Each is one more equally ranked candidate, as clang ranks them.
        if (auto record = cxxRecordEntries_.find(sourceTypeName); record != cxxRecordEntries_.end())
        {
            const auto members = record->second.members;   // usable() may project into the table
            // A name the scalar loop tried was judged by the scalar shapes only; judge it again here.
            std::set<std::string> resultTried;
            for (const auto& candidate : viable) resultTried.insert(candidate.name);
            enumOrPointerResultScan = true;
            for (const auto& member : members)
            {
                TypeAndValue ret;
                if (!member.isConversion || !self->MapCTypeToTypeAndValue(member.retType, ret, true)) continue;
                const std::string spelling = ret.IsPrimitive() && !ret.Pointer
                    ? CanonicalPrimitiveTypeName(ResolveTypeAlias(ret.TypeName)) : SpellType(*this, ret);
                for (const std::string& name : { "operator " + spelling, sourceTypeName + ".operator " + spelling,
                                                 member.name, CxxConstTwinName(member.name) })
                {
                    if (!resultTried.insert(name).second) continue;
                    int candidateReceiverRank = 0;
                    if (!usable(name, returnTypeName, &candidateReceiverRank,
                                nullptr, nullptr, nullptr)) continue;
                    if (info->explicitConversions.count(name) != 0 || member.isExplicit) break;
                    // [over.ics.rank] 4.1: a conversion of a pointer to bool ranks below every other.
                    const auto promoted = enumPromotedTypes_.find(returnTypeName);
                    const int rank = enumBackingTypes.count(returnTypeName) == 0 ? 3
                        : promoted != enumPromotedTypes_.end()
                            && canonical(promoted->second) == resolvedDestType ? 1 : 2;
                    viable.push_back({ name, rank, candidateReceiverRank, returnTypeName });
                    break;
                }
            }
            enumOrPointerResultScan = false;
        }
        // Receiver binding ranks first (clang): a worse-binding candidate never competes with a
        // better-binding one, the exact match included ([over.match.funcs] implicit object, `&&` first).
        int bestReceiverRank = std::numeric_limits<int>::max();
        for (const StandardViable& v : viable) bestReceiverRank = std::min(bestReceiverRank, v.receiverRank);
        if (!exactName.empty() && exactReceiverRank <= bestReceiverRank)
            return exactName;   // the exact match binds as well as any conversion
        std::erase_if(viable, [bestReceiverRank](const StandardViable& v) { return v.receiverRank != bestReceiverRank; });
        if (viable.empty()) return exactName;
        const int bestRank = std::min_element(viable.begin(), viable.end(),
            [](const auto& a, const auto& b) { return a.rank < b.rank; })->rank;
        std::erase_if(viable, [bestRank](const StandardViable& v) { return v.rank != bestRank; });
        if (viable.size() > 1)
        {
            if (ambiguous != nullptr) *ambiguous = true;
            if (ambiguousCandidates != nullptr)
                for (const auto& candidate : viable) ambiguousCandidates->push_back(candidate.name);
            return {};
        }
        if (needsStandardConversion != nullptr) *needsStandardConversion = true;
        if (standardConversionRank != nullptr)
        {
            const std::string enumResult = ResolveEnumTypeName(viable.front().resultTypeName);
            *standardConversionRank = !enumResult.empty()
                ? CxxStandardScalarConversionRank(enumResult, dest.TypeName) : viable.front().rank;
        }
        return viable.front().name;
}

const cflat_cinterop::RawCxxConversionSelection* LLVMBackend::CxxConversionTemplateSelectionFor(
        const NamedVariable& receiver, const TypeAndValue& dest, bool allowExplicit) const
{
        const bool scalarTarget = dest.IsPrimitive() && !dest.Pointer && !dest.ElemPointer;
        const bool pointerTarget = dest.Pointer && !dest.IsFunctionPointer && !dest.IsArrayView
            && !dest.IsInterfacePointer;
        if ((!scalarTarget && !pointerTarget) || dest.IsAlias
            || receiver.TypeAndValue.Pointer || receiver.TypeAndValue.ElemPointer
            || !IsCxxRecord(receiver.TypeAndValue.TypeName)
            || IsCxxObjectRvalue(receiver)
            || receiver.TypeAndValue.IsConstObject() || receiver.TypeAndValue.CxxConstRef())
            return nullptr;
        std::string targetSpelling;
        if (!CxxSpellingForCflatType(ResolveTypeAlias(dest.TypeName), targetSpelling)) return nullptr;
        if (pointerTarget)
        {
            if ((dest.ConstMask & TypeAndValue::ConstBitAt(0)) != 0)
                targetSpelling = "const " + targetSpelling;
            const int depth = dest.ValuePointerDepth();
            if (depth <= 0) return nullptr;
            for (int level = 1; level <= depth; ++level)
            {
                targetSpelling += " *";
                if (level < depth
                    && (dest.ConstMask & TypeAndValue::ConstBitAt(level)) != 0)
                    targetSpelling += " const";
            }
        }
        const std::string targetKey = SqueezeCxxSpelling(targetSpelling);
        auto record = cxxRecordEntries_.find(receiver.TypeAndValue.TypeName);
        if (record == cxxRecordEntries_.end()) return nullptr;
        for (const auto& selection : record->second.conversionSelections)
            if (selection.hasWinner && selection.isTemplate
                && selection.allowExplicit == allowExplicit
                && SqueezeCxxSpelling(selection.targetType) == targetKey)
                return &selection;
        return nullptr;
}

/*
 * Report the ambiguity CxxConversionOperatorTo detected. Split from the lookup because the
 * lookup also runs as an overload-ranking PREDICATE, where LogError (which throws) must not.
 */
void LLVMBackend::ReportAmbiguousCxxConversion(const std::string& sourceTypeName,
                                               const TypeAndValue& dest,
                                               const std::vector<std::string>& candidates) const
{
        TypeAndValue sourceType;
        sourceType.TypeName = sourceTypeName;
        std::string sourceDisplay = SpellType(*this, sourceType);
        if (sourceDisplay.empty()) sourceDisplay = sourceTypeName;
        std::string destDisplay = SpellType(*this, dest);
        if (destDisplay.empty()) destDisplay = dest.TypeName;
        std::string list;
        for (size_t i = 0; i < candidates.size(); ++i)
        {
            if (i > 0) list += " and ";
            list += "'" + candidates[i] + "'";
        }
        LogErrorMessage(
            "conversion from '{}' to '{}' is ambiguous: {} each reach it through one standard"
            " conversion. Cast to the conversion's own type first.",
            { sourceDisplay, destDisplay, list });
}

bool LLVMBackend::ApplyCxxConversionOperator(NamedVariable& nv, const TypeAndValue& dest,
                                             bool allowExplicit, bool bindScalarReference,
                                             const std::string& provenOperator,
                                             TypeAndValue* intermediate,
                                             bool allowPointerToVoidStandardConversion)
{
        if (nv.Primary == nullptr && nv.Storage == nullptr) return false;
        const std::string sourceTypeName = nv.TypeAndValue.TypeName;
        if (nv.TypeAndValue.Pointer || nv.TypeAndValue.ElemPointer) return false;
        // CXXCALL4: judged against the referent; a `T&` result of exactly T binds its address,
        // any other result converts to a value the call binds like a literal.
        const bool enumReferenceDest = enumBackingTypes.count(dest.TypeName) != 0;
        const bool mutableScalarReference = IsCxxScalarReferenceDest(dest, enumReferenceDest, false);
        if ((mutableScalarReference || IsCxxScalarReferenceDest(dest, enumReferenceDest, true))
            && IsCxxRecord(sourceTypeName))
        {
            // Copies: the lookups may project into functionTable, which can hold `dest`.
            const TypeAndValue referenceDest = dest;
            const TypeAndValue referent = ScalarArgumentReferent(referenceDest);
            // CXXCALL5: a non-const `T&` binds only what the predicate proved, an exact `T&` result;
            // CXXCALL6: that very conversion is called (a by-value lookup may find another one).
            std::string proven;
            if (mutableScalarReference)
            {
                proven = CxxConversionOperatorTo(sourceTypeName, referenceDest, allowExplicit, nullptr, nullptr,
                                                 nullptr, &nv);
                if (proven.empty()) return false;
            }
            if (!referent.Pointer)
                return ApplyCxxConversionOperator(nv, referent, allowExplicit, /*bindScalarReference*/ true,
                                                  proven, intermediate);
        }
        if (!allowExplicit)
            if (const auto* selection = CxxConversionTemplateSelectionFor(nv, dest, false);
                selection != nullptr
                && (selection->isDeleted || selection->access != cflat_cinterop::AccessPublic))
            {
                if (selection->isDeleted)
                {
                    LogError("member conversion function template of C++ class '"
                             + DisplayCxxClassName(sourceTypeName)
                             + "' is deleted (clang selected it for this conversion)");
                }
                else
                    LogError("member conversion function template of C++ class '"
                             + DisplayCxxClassName(sourceTypeName)
                             + "' is inaccessible (clang selected it for this conversion)");
            }
        bool needsStandard = false;
        bool ambiguous = false;
        std::vector<std::string> ambiguousCandidates;
        std::string selectedIdentity;
        const std::string opName = !provenOperator.empty() ? provenOperator
            : CxxConversionOperatorTo(sourceTypeName, dest, allowExplicit, &needsStandard, &ambiguous,
                                      &ambiguousCandidates, &nv, nullptr, true, true, nullptr,
                                      &selectedIdentity, allowPointerToVoidStandardConversion);
        // A materialization site is the one place the ambiguity can be reported; the ranking
        // predicate shares this lookup and must stay silent (LogError throws).
        if (ambiguous) ReportAmbiguousCxxConversion(sourceTypeName, dest, ambiguousCandidates);
        if (opName.empty()) return false;

        auto argNV = nv;
        argNV.TypeAndValue.VariableName.clear();
        /*
         * CXXCALL7: a temporary receiver binds no `T& p0`; C++ converts the prvalue in place and it lives
         * to the end of the full-expression, so call the rvalue-receiver twin (clang decides viability).
         */
        std::string calledName = selectedIdentity.empty() ? opName
            : "__cflat_conversion_candidate$" + selectedIdentity;
        if (auto request = cxxConversionTemplateRequests_.find(opName);
            request != cxxConversionTemplateRequests_.end() && IsCxxRvalueReferenceArgument(argNV))
        {
            const CxxConversionTemplateRequest original = request->second;
            std::string twinError;
            if (!RequestCxxConversionOperatorTemplate(original.typeName, original.targetType, original.receiverConst,
                                                      original.allowExplicit, calledName, twinError,
                                                      original.lvalueReference, /*rvalueReceiver*/ true))
            {
                LogErrorMessage("the conversion template 'operator {}{}' of C++ class '{}' cannot convert a "
                                "temporary: {}",
                                { SpellType(*this, TypeAndValue{ .TypeName = original.targetType }),
                                  original.lvalueReference ? "&" : "", DisplayCxxClassName(sourceTypeName),
                                  CxxFirstDiagnosticLine(twinError) });
                return false;
            }
        }
        auto savedReturnType = lastCallReturnType;
        bool savedReturnsOwned = lastCallReturnsOwned;
        bool savedOwningResult = lastOwningResult;
        llvm::Value* result = CreateOverloadedFunctionCall(calledName, { argNV });
        const TypeAndValue conversionReturnType = lastCallReturnType;
        lastCallReturnType = savedReturnType;
        lastCallReturnsOwned = savedReturnsOwned;
        lastOwningResult = savedOwningResult;
        if (result == nullptr) return false;
        // The operator's own result: a brace narrowing check judges this, not the converted value.
        if (intermediate != nullptr) *intermediate = conversionReturnType;

        // CXXCALL4: a pointer (or `T* const&`) result into bool is its null test.
        if (!dest.Pointer && CanonicalPrimitiveTypeName(ResolveTypeAlias(dest.TypeName)) == "bool"
            && (conversionReturnType.IsCxxRefToPointer
                || (conversionReturnType.Pointer && !conversionReturnType.IsAlias
                    && !conversionReturnType.IsCxxRef()))
            && result->getType()->isPointerTy())
        {
            if (conversionReturnType.IsCxxRefToPointer)
                result = builder->CreateLoad(builder->getPtrTy(), result, "cxx.conversion.ptr");
            result = builder->CreateICmpNE(result,
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(result->getType())),
                "cxx.conversion.bool");
            llvm::Type* destLLVM = GetType(const_cast<TypeAndValue&>(dest));
            if (destLLVM == nullptr) return false;
            if (destLLVM != result->getType()) result = builder->CreateZExt(result, destLLVM);
            nv.Primary = result;
            nv.Storage = nullptr;
            nv.TypeAndValue = dest;
            nv.TypeAndValue.VariableName.clear();
            return true;
        }

        // A scalar `T&` return is an address too (MIX4: `operator const double&()`).
        const bool scalarRefReturn = conversionReturnType.IsCxxRef()
            && !conversionReturnType.IsCxxRefToPointer && !IsCxxRecord(dest.TypeName);
        // A class reference dest (a member's `const X&` arrives without Pointer) binds below.
        const bool classReferenceDest = (dest.IsAlias || dest.IsRvalueRef) && IsCxxRecord(dest.TypeName);
        if (!dest.Pointer && !classReferenceDest && (conversionReturnType.Pointer || scalarRefReturn)
            && conversionReturnType.TypeName == dest.TypeName
            && result->getType()->isPointerTy())
        {
            llvm::Type* referentType = GetType(const_cast<TypeAndValue&>(dest));
            if (referentType == nullptr) return false;
            if (bindScalarReference && scalarRefReturn && !needsStandard)
            {
                // The returned lvalue itself: the `const T&` parameter aliases the referent.
                nv.Primary = nullptr;
                nv.Storage = result;
                nv.BaseType = referentType;
                nv.TypeAndValue = dest;
                nv.TypeAndValue.VariableName.clear();
                return true;
            }
            result = builder->CreateLoad(referentType, result, "cxx.conversion.ref");
        }
        // CXXCALL3: a scalar `const int&` result into another scalar (double) loads the int, then
        // converts like clang (lvalue-to-rvalue before the standard conversion).
        else if (scalarRefReturn && !dest.Pointer && !dest.IsAlias && !dest.IsRvalueRef
                 && !IsCxxRecord(dest.TypeName) && !IsCxxRecord(conversionReturnType.TypeName)
                 && result->getType()->isPointerTy())
        {
            llvm::Type* referentType = GetType(TypeAndValue{ .TypeName = conversionReturnType.TypeName });
            if (referentType == nullptr || referentType->isPointerTy() || referentType->isStructTy())
                return false;
            result = builder->CreateLoad(referentType, result, "cxx.conversion.ref");
        }

        // `operator D*()` into a `P*` parameter: the base subobject sits at D's base offset.
        if (dest.Pointer && conversionReturnType.Pointer && result->getType()->isPointerTy())
            result = AdjustCxxPointerForStore(dest, conversionReturnType, result,
                                              "the conversion result");

        if (dest.IsAlias && IsCxxRecord(dest.TypeName) && !conversionReturnType.IsAlias
            && !conversionReturnType.Pointer && conversionReturnType.TypeName == dest.TypeName
            && result->getType()->isStructTy())
        {
            llvm::Value* slot = StorageOfLoadedCxxObject(result);
            if (slot == nullptr)
            {
                llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = dest.TypeName });
                if (objectType == nullptr) return false;
                slot = CreateAlloca(objectType);
                builder->CreateStore(result, slot);
                if (IsForeignNontrivialCxxClass(dest.TypeName))
                    RegisterOwnedStructTemp(slot, dest.TypeName);
            }
            nv.Primary = slot;
            nv.Storage = nullptr;
            nv.BaseType = GetType(const_cast<TypeAndValue&>(dest));
            nv.TypeAndValue = dest;
            nv.TypeAndValue.SetCxxConstRef(dest.CxxConstRef()
                || conversionReturnType.CxxConstRef());
            nv.TypeAndValue.VariableName.clear();
            return true;
        }

        // A reference result (`X&` or `X&&`) is the referent's address: bind it, never copy.
        if (classReferenceDest
            && (conversionReturnType.IsAlias
                || (conversionReturnType.IsRvalueRef && conversionReturnType.Pointer))
            && result->getType()->isPointerTy())
        {
            // A member's `D&` result arrives without Pointer, so the base adjust above skipped it.
            if (!(dest.Pointer && conversionReturnType.Pointer))
            {
                TypeAndValue destPointer = dest;
                TypeAndValue resultPointer = conversionReturnType;
                destPointer.Pointer = resultPointer.Pointer = true;
                result = AdjustCxxPointerForStore(destPointer, resultPointer, result,
                                                  "the conversion result");
            }
            nv.Primary = dest.IsRvalueRef ? result : nullptr;
            nv.Storage = dest.IsRvalueRef ? nullptr : result;
            nv.BaseType = GetType(const_cast<TypeAndValue&>(dest));
            nv.TypeAndValue = dest;
            // The referent stays const through lowering: a const result never reaches a mutable dest.
            nv.TypeAndValue.SetCxxConstRef(dest.CxxConstRef() || conversionReturnType.CxxConstRef());
            nv.TypeAndValue.VariableName.clear();
            return true;
        }

        if (!dest.Pointer && !dest.IsAlias && IsCxxRecord(dest.TypeName)
            && !conversionReturnType.IsAlias && !conversionReturnType.Pointer
            && conversionReturnType.TypeName == dest.TypeName
            && result->getType()->isStructTy())
        {
            llvm::Value* slot = StorageOfLoadedCxxObject(result);
            if (slot == nullptr)
            {
                llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = dest.TypeName });
                if (objectType == nullptr) return false;
                slot = CreateAlloca(objectType);
                builder->CreateStore(result, slot);
                if (IsForeignNontrivialCxxClass(dest.TypeName))
                    RegisterOwnedStructTemp(slot, dest.TypeName);
            }
            nv.Storage = slot;
            nv.BaseType = GetType(TypeAndValue{ .TypeName = dest.TypeName });
            if (nv.BaseType == nullptr) return false;
            nv.Primary = CreateLoad(nv.BaseType, slot);
            nv.TypeAndValue = dest;
            nv.TypeAndValue.VariableName.clear();
            nv.IsRvalue = true;
            nv.IsCxxPrvalueTemp = true;
            return true;
        }

        if (needsStandard)
        {
            llvm::Type* destLLVM = GetType(const_cast<TypeAndValue&>(dest));
            if (destLLVM == nullptr) return false;
            // An explicit '(T)conv' reaches here with allowExplicit; only an implicit store is refused.
            if (!allowExplicit) RefuseImplicitFloatToInt(result, destLLVM, dest.IsUnsignedInteger() != -1);
            if (result->getType() != destLLVM)
                // The conversion's own return signedness picks the extension: unsigned zero-extends.
                result = CreateCast(result, destLLVM,
                                    conversionReturnType.IsUnsignedInteger() == -1
                                        && !result->getType()->isIntegerTy(1),
                                    dest.IsUnsignedInteger() != -1);
        }
        nv.Primary = result;
        nv.Storage = nullptr;
        nv.TypeAndValue = dest;
        nv.TypeAndValue.VariableName.clear();
        return true;
}

/*
 * Value-level entry to the conversion-operator path, for sites that hold only the lowered
 * value (CreateAssignment). IMPLICIT conversions only: an `explicit operator T` is reserved
 * for a cast and for a boolean context.
 */
llvm::Value* LLVMBackend::ConvertViaImplicitConversionOperator(llvm::Value* value,
                                                               const TypeAndValue& dest,
                                                               const NamedVariable* sourceShape,
                                                               TypeAndValue* intermediate)
{
        auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
            value != nullptr ? value->getType() : nullptr);
        if (st == nullptr || st->isLiteral() || !st->hasName()) return nullptr;
        NamedVariable nv = sourceShape != nullptr ? *sourceShape : NamedVariable{};
        nv.Primary = value;
        nv.BaseType = value->getType();
        if (nv.TypeAndValue.TypeName.empty())
            nv.TypeAndValue.TypeName = st->getName().str();
        if (sourceShape == nullptr)
            nv.Storage = StorageOfLoadedCxxObject(value);
        // C++ permits operator T*() then T* -> void* for an initializer or assignment too.
        const bool voidPointerDest = dest.TypeName == "void" && dest.ValuePointerDepth() == 1;
        if (!ApplyCxxConversionOperator(nv, dest, /*allowExplicit*/ false, /*bindScalarReference*/ false,
                                        /*provenOperator*/ {}, intermediate, voidPointerDest))
            return nullptr;
        return nv.Primary;
}

/*
 * Value-level entry for a site that knows only the lowered destination TYPE (CreateCast, which
 * the declaration initializer `int i = k;` reaches). IMPLICIT conversions only.
 */
llvm::Value* LLVMBackend::ConvertAggregateViaImplicitConversionOperator(llvm::Value* value,
                                                                        llvm::Type* destType)
{
        if (destType == nullptr
            || (!destType->isIntegerTy() && !destType->isFloatingPointTy()
                && !destType->isPointerTy()))
            return nullptr;
        auto* st = llvm::dyn_cast_or_null<llvm::StructType>(
            value != nullptr ? value->getType() : nullptr);
        if (st == nullptr || st->isLiteral() || !st->hasName()) return nullptr;
        if (destType->isPointerTy())
        {
            const std::string sourceType = st->getName().str();
            EnsureCxxConversionOperatorsProjected(sourceType);
            std::set<std::string> visited;
            auto find = [&](auto&& self, const std::string& owner) -> llvm::Value* {
                if (!visited.insert(owner).second) return nullptr;
                if (const auto* info = GetCxxClassInfo(owner))
                    for (const auto& method : info->directMethods)
                        if (method.spellable && method.raw.isConversion && !method.raw.isExplicit
                            && !method.raw.isDeleted && method.raw.bindRefusal.empty()
                            && method.ret.Pointer && !method.ret.ElemPointer
                            && GetType(const_cast<TypeAndValue&>(method.ret)) == destType)
                            if (auto* converted = ConvertViaImplicitConversionOperator(value, method.ret))
                                return converted;
                if (auto record = cxxRecordEntries_.find(owner); record != cxxRecordEntries_.end())
                    for (const auto& base : record->second.bases)
                    {
                        const std::string baseName = ResolveCxxBaseRecordName(base);
                        if (!baseName.empty())
                            if (auto* converted = self(self, baseName)) return converted;
                    }
                return nullptr;
            };
            return find(find, sourceType);
        }
        for (const std::string& spelling : ScalarConversionSpellings())
        {
            TypeAndValue dest;
            dest.TypeName = spelling;
            if (GetType(dest) != destType) continue;
            return ConvertViaImplicitConversionOperator(value, dest);
        }
        return nullptr;
}

/*
 * Ranking helper for the conversion-OPERATOR branch of overload scoring: reports the operator
 * that binds `arg` to `param` and accumulates this candidate's user-defined-conversion cost.
 * Preserve ambiguous sequences as distinct candidates so overload ranking cannot pick one.
 */
std::string LLVMBackend::ScoreCxxConversionOperatorArgument(const NamedVariable& arg,
                                                            const TypeAndValue& param,
                                                            bool preserveAmbiguous,
                                                            bool& needsStandardConversion,
                                                            int& userConversions,
                                                            int& userConversionCost,
                                                            std::string& userConversionNames) const
{
        needsStandardConversion = false;
        bool ambiguous = false;
        bool derived = false;
        int standardConversionRank = 0;
        std::vector<std::string> ambiguousCandidates;
        std::string opName = CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param,
                                                           false, &needsStandardConversion,
                                                           &ambiguous, &ambiguousCandidates,
                                                           &arg, &derived, true,
                                                           !preserveAmbiguous, &standardConversionRank,
                                                           nullptr,
                                                           !preserveAmbiguous && param.TypeName == "void");
        if (ambiguous)
        {
            if (!preserveAmbiguous) return {};
            needsStandardConversion = true;
            ++userConversions;
            ++userConversionCost;
            userConversionNames += "ambiguous{" + param.TypeName + ":";
            for (const auto& candidate : ambiguousCandidates)
                userConversionNames += candidate + ",";
            userConversionNames += "}|";
            return "ambiguous conversion";
        }
        if (opName.empty()) return {};
        ++userConversions;
        if (needsStandardConversion) userConversionCost += standardConversionRank;
        userConversionNames += "op@" + opName + "|";
        return opName;
}
