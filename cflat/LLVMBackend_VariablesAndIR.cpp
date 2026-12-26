#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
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

#if defined(__APPLE__)
// Step 3 (macOS self-contained link): harvest libSystem's exported symbols from
// the live dyld shared cache to synthesize a linker stub, so -o needs no SDK.
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <cstring>
#include <sys/sysctl.h>
#endif

// ---- Definitions moved out of LLVMBackend.h (VariablesAndIR) ----

llvm::GlobalVariable* LLVMBackend::CreateGlobalVariable(TypeAndValue typeValue, llvm::Constant* initValue,
                                                        bool threadLocal, uint64_t userAlign,
                                                        bool externalDecl, bool srcIsUnsigned,
                                                        const std::string& linkageName)
{
        // A file-scope global never passes through CreateLocalVariable.
        if (!typeValue.Pointer)
            RecordInterfaceMaterialization(typeValue.TypeName, "the type of a global variable");
        if (!typeValue.Pointer) RequestDeferredCxxPointerPointee(typeValue.TypeName);  // layout consumer
        llvm::Type* destinationType = GetType(typeValue);
        // An incomplete C array declaration (`extern char *tzname[]`) has no extent: [0 x T], like clang.
        if (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(destinationType);
            array != nullptr && externalDecl && typeValue.IsFlexibleArrayMember)
            destinationType = llvm::ArrayType::get(array->getElementType(), 0);
        // A defined global of an unsized shell (or a fixed array of one) has no layout to store; a
        // refused C++ class names its own reason, anything else gets the local path's message.
        if (!externalDecl && !typeValue.Pointer && destinationType != nullptr && !destinationType->isSized())
        {
            // A generic instance's shell is still filled in later (its body is instantiated after
            // the global is declared), so only a non-generic shell is final here.
            const std::string resolvedName = ResolveTypeAlias(typeValue.TypeName);
            bool refused = RejectUnsizedCxxLayout(destinationType);
            if (!refused && MangledBase(resolvedName) == resolvedName)
            {
                LogError(std::format(
                    "type '{}' is incomplete here (its layout is not available at this point); "
                    "it can only be used through a pointer", SpellType(*this, typeValue)));
                refused = true;
            }
            if (refused)
            {
                destinationType = builder->getInt8Ty();  // sized placeholder; the error aborts the compile
                initValue = nullptr;
            }
        }
        if (initValue)
        {
            // A zero constant on an array view (`float[] g = 0.0;`) is the null view, as for a
            // local (T200). The global path has no cast to do it, so it is done here.
            if (typeValue.IsArrayView && destinationType->isPointerTy() && initValue->isNullValue())
                initValue = llvm::Constant::getNullValue(destinationType);
            else if (auto intValue = llvm::dyn_cast<llvm::ConstantInt>(initValue))
            {
                // An FP global from an integer literal (`float g = 1;`) - legal for a LOCAL, and
                // the int path below asks a non-integer type for its bit width.
                if (destinationType->isFloatingPointTy())
                {
                    initValue = ConvertIntegerConstantToFloatingPoint(
                        intValue, destinationType, srcIsUnsigned);
                }
                else if (destinationType->isIntegerTy()
                    && intValue->getIntegerType()->getBitWidth() != destinationType->getIntegerBitWidth())
                {
                    // Extend/truncate as an APInt: getIntN takes uint64_t, so a negative
                    // getSExtValue would arrive as 0xFFFF... and fail LLVM 23's bit-width check.
                    // A bool (i1) source is unsigned in C: `int g = true;` is 1, not -1.
                    const bool zeroExtend = srcIsUnsigned || intValue->getType()->isIntegerTy(1);
                    unsigned destBits = destinationType->getIntegerBitWidth();
                    // A bool global is a truth test (`bool g = 2;` is true), never a 1-bit truncation.
                    if (destBits == 1)
                        initValue = llvm::ConstantInt::getBool(*context, !intValue->isZero());
                    else
                        initValue = llvm::ConstantInt::get(*context, zeroExtend
                            ? intValue->getValue().zextOrTrunc(destBits)
                            : intValue->getValue().sextOrTrunc(destBits));
                }
            }
            else if (auto fpValue = llvm::dyn_cast<llvm::ConstantFP>(initValue);
                     fpValue != nullptr && destinationType->isIntegerTy())
            {
                // A floating literal initializing an integer global (`u32 g = 3000000000.5;`):
                // truncate toward zero into the destination's signedness, as clang does. A bool
                // global is a truth test. Out-of-range values saturate here (clang: UB).
                if (destinationType->isIntegerTy(1))
                {
                    initValue = llvm::ConstantInt::getBool(*context, !fpValue->getValueAPF().isZero());
                }
                else
                {
                    unsigned destBits = destinationType->getIntegerBitWidth();
                    bool destIsUnsigned = typeValue.IsUnsignedInteger() != -1;
                    llvm::APSInt converted(destBits, destIsUnsigned);
                    bool isExact = false;
                    RefuseImplicitFloatToInt(fpValue, destinationType, typeValue.IsUnsignedInteger() != -1);
                    fpValue->getValueAPF().convertToInteger(converted, llvm::APFloat::rmTowardZero, &isExact);
                    initValue = llvm::ConstantInt::get(*context, converted);
                }
            }
            else if (auto fpValue = llvm::dyn_cast<llvm::ConstantFP>(initValue))
            {
                // Convert an FP constant to the global's FP type like a local (`float g = 3.7;`):
                // round to nearest, an out-of-range double becomes inf, as clang does.
                if (destinationType->isFloatingPointTy() && fpValue->getType() != destinationType)
                {
                    llvm::APFloat widened = fpValue->getValueAPF();
                    bool losesInfo = false;
                    widened.convert(destinationType->getFltSemantics(),
                        llvm::APFloat::rmNearestTiesToEven, &losesInfo);
                    initValue = llvm::ConstantFP::get(destinationType->getContext(), widened);
                }
            }
            // Coerce a null-value (e.g. nullptr) to the destination type when types differ.
            // Handles fat-ptr structs and function pointers initialized with = nullptr.
            else if (initValue->isNullValue() && initValue->getType() != destinationType)
            {
                initValue = llvm::Constant::getNullValue(destinationType);
            }
        }
        else if (!externalDecl)
        {
            // Zero-initialize - works for all types: primitives, pointers, structs, fat-ptrs.
            initValue = llvm::Constant::getNullValue(destinationType);
        }
        // externalDecl with no initValue: leave initValue null so the GlobalVariable below is a
        // declaration (external reference), not a definition.

        // A global's initializer is a Constant, so nothing casts it: a single non-aggregate value
        // on aggregate/vector storage fails module verification with no source location.
        if (initValue != nullptr && initValue->containsUndefOrPoisonElement())
            LogError(std::format("global variable '{}' initializer contains poison or undef",
                                 typeValue.VariableName));
        bool destIsWideStorage = destinationType != nullptr
            && (destinationType->isAggregateType() || destinationType->isVectorTy());
        bool srcIsSingleValue = initValue != nullptr
            && !initValue->getType()->isAggregateType() && !initValue->getType()->isVectorTy();
        if (destIsWideStorage && srcIsSingleValue && initValue->getType() != destinationType)
        {
            const std::string elementTypeSpelling = SpellType(*this, typeValue);
            if (initValue->getType()->isPointerTy())
                LogError(std::format(
                    "cannot initialize global {} '{}' from a pointer value or a string literal - "
                    "CFlat has no C-style character-array initializer. Use a brace list "
                    "('{{'a','b',...}}'), '= default' to zero it, or declare '{}' as a pointer or a "
                    "'string' to point at the literal.",
                    DescribeAggregateStorageShape(destinationType, elementTypeSpelling),
                    typeValue.VariableName, typeValue.VariableName));
            std::string declText = typeValue.IsSimd
                ? std::format("simd<{},{}>",
                    SpellType(*this, TypeAndValue{ .TypeName = typeValue.TypeName }), typeValue.SimdLanes)
                : elementTypeSpelling;
            LogError(std::format(
                "cannot initialize global '{} {}' from a single scalar value - it names {}, which "
                "is not assignable from one value. Use a brace list ('{{...}}') to fill it, or "
                "'= default' to zero it.",
                declText, typeValue.VariableName,
                destinationType->isVectorTy()
                    ? std::format("simd vector storage with {} lanes",
                                  llvm::cast<llvm::FixedVectorType>(destinationType)->getNumElements())
                    : DescribeAggregateStorageShape(destinationType, elementTypeSpelling)));
        }

        if (initValue != nullptr && destinationType != nullptr && initValue->getType() != destinationType)
            LogError(std::format("global variable '{}' initializer type does not match its declared type",
                                 typeValue.VariableName));

        // Extern globals link to the bare C symbol: a namespaced declaration like
        // os.posix's `stdout` must resolve to libc `stdout`, not a symbol literally
        // named "os.posix.stdout". This mirrors extern functions (whose linkage name
        // is the un-namespaced name). The full namespaced name stays the cflat lookup
        // key below. Non-namespaced externs (no '.') and definitions are unaffected.
        std::string symbolName = typeValue.VariableName;
        if (!linkageName.empty())
            symbolName = linkageName;
        else if (externalDecl)
        {
            auto dot = symbolName.find_last_of('.');
            if (dot != std::string::npos) symbolName = symbolName.substr(dot + 1);
        }

        llvm::GlobalVariable* gVar = nullptr;
        {
            auto it = globalNamedVariable.find(typeValue.VariableName);
            if (it != globalNamedVariable.end() && it->second->getValueType() == destinationType
                && ((externalDecl && it->second->getMetadata("cflat.forward_external"))
                    || (!externalDecl && it->second->getMetadata("cflat.forward_definition"))))
            {
                gVar = it->second;
                if (!externalDecl)
                {
                    gVar->setInitializer(initValue);
                    gVar->setMetadata("cflat.forward_definition", nullptr);
                    gVar->setMetadata("cflat.early_static", nullptr);
                }
            }
            // Bodies above were compiled against the early storage; a second one would leave them behind.
            else if (it != globalNamedVariable.end() && it->second->getMetadata("cflat.early_static"))
            {
                if (!it->second->use_empty())
                    LogError(std::format("'{}' is used above its declaration, which its type does not allow; "
                                         "declare the owning type earlier", typeValue.VariableName));
                it->second->eraseFromParent();
                globalNamedVariable.erase(it);
            }
        }
        if (!externalDecl && gVar == nullptr)
        {
            auto* declared = module->getNamedGlobal(symbolName);
            if (declared != nullptr && declared->getValueType() == destinationType
                && ((declared->getMetadata("cflat.forward_external") && declared->isDeclaration())
                    || declared->getMetadata("cflat.forward_definition")))
            {
                gVar = declared;
                gVar->setInitializer(initValue);
                gVar->setMetadata("cflat.forward_external", nullptr);
                gVar->setMetadata("cflat.forward_definition", nullptr);
            }
        }
        // A C++ companion may already carry the definition of an inline template static. Reuse
        // that exact symbol instead of creating LLVM's suffixed duplicate (count.3), which would
        // split CFlat reads from C++ member functions that reference the unsuffixed symbol.
        if (externalDecl && !linkageName.empty())
            if (auto* existing = module->getNamedGlobal(symbolName);
                existing != nullptr && existing->getValueType() == destinationType)
                gVar = existing;
        if (gVar == nullptr)
            gVar = new llvm::GlobalVariable(
                *module,
                destinationType,
                false, // isConstant
                llvm::GlobalValue::LinkageTypes::ExternalLinkage,
                initValue, // Initial value
                symbolName // Name (bare C symbol for externs)
            );

        if (threadLocal)
            gVar->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);

        // Apply effective alignment (decl-level alignas, struct alignas, or ABI).
        uint64_t effAlign = GetEffectiveAlignmentForType(typeValue.TypeName, destinationType);
        if (userAlign > effAlign) effAlign = userAlign;
        // Floor thread-locals at 16: the store vectorizer pairs adjacent 8-byte field stores into
        // a 16-byte aligned store (vmovaps), and emutls (--run) allocates each TLS block on the
        // global's declared alignment. Without an explicit 16 here the control records 8 and the
        // aligned store faults. Native .tls over-aligns the section to 16, so this only bites --run.
        if (threadLocal && effAlign < 16) effAlign = 16;
        uint64_t abiAlign = (destinationType && destinationType->isSized())
            ? module->getDataLayout().getABITypeAlign(destinationType).value() : 0;
        if (effAlign > abiAlign)
            gVar->setAlignment(llvm::Align(effAlign));

        // File-scope lock group: stamp the guardian onto the global so identifier
        // resolution can enforce the lock-set on every access.
        if (!pendingGlobalGuardedBy.empty())
            typeValue.Rare.mut().GuardedBy = pendingGlobalGuardedBy;

        globalNamedVariable[typeValue.VariableName] = gVar;
        if (typeValue.IsArrayView && !externalDecl && !gVar->getMetadata("cflat.array-view.length"))
        {
            auto* lengthTy = builder->getInt64Ty();
            auto* lengthGlobal = new llvm::GlobalVariable(*module, lengthTy, false,
                llvm::GlobalValue::InternalLinkage, builder->getInt64(-1),
                gVar->getName() + ".raw_array_count");
            if (threadLocal)
                lengthGlobal->setThreadLocalMode(llvm::GlobalVariable::GeneralDynamicTLSModel);
            gVar->setMetadata("cflat.array-view.length",
                llvm::MDNode::get(*context, llvm::ValueAsMetadata::get(lengthGlobal)));
            gVar->setMetadata("cflat.array-view.length-known",
                llvm::MDNode::get(*context, llvm::MDString::get(*context, "0")));
        }

        // q11 ruling point 4: a global / `static` owner is NEVER destructed - its lifetime cannot
        // be proven, so no exit-time teardown is synthesized. Core globals, externs and
        // thread-locals were already excluded here before the ruling; it extends that to user
        // globals, making the two storage arms agree. Deterministic cleanup is spelled
        // `move g` into a local, which re-initializes the storage and destructs at scope exit.

        if (symbolSink_ && !typeValue.VariableName.empty())
            symbolSink_->RegisterVariable(typeValue.VariableName, typeValue.TypeName,
                                          SpellTypeForSymbolDump(*this, typeValue));

        if (diBuilder && diFile && !typeValue.VariableName.empty() && !externalDecl)
        {
            llvm::DIFile* gvFile = GetDIFileForCurrentSource();
            if (!gvFile) gvFile = diFile;
            pendingGlobalDI_.push_back({gVar, typeValue, gvFile, (unsigned)currentLine,
                compileUnit, false});
        }

        // Last use of typeValue: a header import registers thousands of these, so move it in.
        auto& recordedType = globalVariableTypes[typeValue.VariableName];
        recordedType = std::move(typeValue);
        return gVar;
    }

llvm::AllocaInst* LLVMBackend::AllocaAtEntry(llvm::Type* type, llvm::Value* arraySize, const llvm::Twine& name, uint64_t align)
{
        // A requested alignment below the type's preferred one (a recipe computed while the struct
        // was a shell) falls back to LLVM's default; a higher slot alignment is always safe.
        if (align != 0 && type->isSized()
            && align < module->getDataLayout().getPrefTypeAlign(type).value())
            align = 0;
        llvm::Type* alignedType = type;
        while (auto* arrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(alignedType))
            alignedType = arrayType->getElementType();
        if (auto* structType = llvm::dyn_cast_or_null<llvm::StructType>(alignedType))
        {
            const std::string typeName = structType->getName().str();
            // Raise only above LLVM's preferred alignment (alignas); 0 keeps the default and the
            // deferred fixup for a struct that is not sized yet.
            if (dataStructures.contains(typeName) && type->isSized())
            {
                const uint64_t effective = GetEffectiveAlignmentForType(typeName, structType);
                if (effective > module->getDataLayout().getPrefTypeAlign(type).value())
                    align = std::max(align, effective);
            }
        }
        // A struct whose by-value member is still a shell: no layout query yet (LLVM caches the
        // first one), alignment 1 until it is sized.
        const bool unsized = !type->isSized();
        auto create = [&](auto& b, llvm::Value* count) -> llvm::AllocaInst* {
            if (!unsized) return b.CreateAlloca(type, count, name);
            return b.Insert(new llvm::AllocaInst(type, module->getDataLayout().getAllocaAddrSpace(),
                                                 count, llvm::Align(1)), name);
        };
        llvm::AllocaInst* a;
        if (arraySize != nullptr)
        {
            a = create(*builder, arraySize);
        }
        else
        {
            auto* currentBlock = builder->GetInsertBlock();
            auto* entryBlock = &currentBlock->getParent()->getEntryBlock();
            if (currentBlock == entryBlock)
            {
                a = create(*builder, nullptr);
            }
            else
            {
                llvm::IRBuilder<> eb(entryBlock, entryBlock->begin());
                a = create(eb, nullptr);
            }
        }
        if (align != 0)
            a->setAlignment(llvm::Align(align));
        else if (unsized)
            RecordUnsizedAlignFixup(a, type);
        if (unwindScratchAllocas_ != nullptr) unwindScratchAllocas_->push_back(a);
        return a;
    }

void LLVMBackend::NoteStructBodySet(llvm::StructType* type)
{
        // A call returning this type while opaque may have cached an empty layout for it.
        if (!opaqueReturnDiscardSites_.empty())
            module->setDataLayout(llvm::DataLayout(module->getDataLayout().getStringRepresentation()));
        if (!type->isSized())
        {
            unsizedStructBodies_.push_back(type);
            return;
        }
        if (unsizedStructBodies_.empty()) return;
        std::erase_if(unsizedStructBodies_, [](llvm::StructType* t) { return t->isSized(); });
        // A layout taken while a member was a shell is cached with it empty: drop the cache, every
        // layout is recomputed on its next query.
        llvm::DataLayout fresh(module->getDataLayout());
        module->setDataLayout(fresh);
    }

void LLVMBackend::CreateOwnOriginSlot(llvm::Value* storage)
{
        if (!sanitizeOwnership_ || storage == nullptr) return;
        if (ownOriginSlots_.count(storage)) return;
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(storage))
        {
            auto* origin = new llvm::GlobalVariable(
                *module, builder->getInt64Ty(), false, llvm::GlobalValue::InternalLinkage,
                builder->getInt64(0), global->getName() + ".own_origin");
            origin->setAlignment(llvm::Align(8));
            ownOriginSlots_[storage] = origin;
            return;
        }
        auto* slot = AllocaAtEntry(builder->getInt64Ty(), nullptr, "own_origin");
        builder->CreateStore(builder->getInt64(0), slot);
        ownOriginSlots_[storage] = slot;
    }

void LLVMBackend::SetOwnMoveOrigin(llvm::Value* storage, size_t line, size_t col)
{
        if (!sanitizeOwnership_ || storage == nullptr) return;
        auto it = ownOriginSlots_.find(storage);
        if (it == ownOriginSlots_.end()) return;
        uint64_t enc = ((uint64_t)line << 32) | (uint32_t)col;
        builder->CreateStore(builder->getInt64(enc), it->second);
    }

void LLVMBackend::ClearOwnMoveOrigin(llvm::Value* storage)
{
        if (!sanitizeOwnership_ || storage == nullptr) return;
        auto it = ownOriginSlots_.find(storage);
        if (it == ownOriginSlots_.end()) return;
        builder->CreateStore(builder->getInt64(0), it->second);
    }

void LLVMBackend::InitializeSkippedSwitchLocal(llvm::BasicBlock* dispatchBlock,
                                                llvm::AllocaInst* storage,
                                                llvm::Value* rawArrayLengthStorage,
                                                llvm::AllocaInst* ownFlag,
                                                llvm::Value* conditionalDropFlag)
{
        if (dispatchBlock == nullptr || storage == nullptr || storage->getParent() == nullptr
            || storage->getFunction() != dispatchBlock->getParent()
            || storage->getParent() != &storage->getFunction()->getEntryBlock())
            return;

        auto* terminator = dispatchBlock->getTerminator();
        if (terminator == nullptr) return;

        auto savedIP = builder->saveIP();
        auto savedDebugLoc = builder->getCurrentDebugLocation();
        builder->SetInsertPoint(terminator);
        builder->SetCurrentDebugLocation(llvm::DebugLoc());
        auto* storageType = storage->getAllocatedType();
        if (storageType->isSized())
            builder->CreateStore(llvm::Constant::getNullValue(storageType), storage);
        if (rawArrayLengthStorage != nullptr)
            builder->CreateStore(builder->getInt64(-1), rawArrayLengthStorage);
        if (ownFlag != nullptr)
            builder->CreateStore(llvm::ConstantInt::getFalse(ownFlag->getAllocatedType()), ownFlag);
        if (conditionalDropFlag != nullptr)
            builder->CreateStore(builder->getInt1(false), conditionalDropFlag);
        ClearOwnMoveOrigin(storage);
        builder->restoreIP(savedIP);
        builder->SetCurrentDebugLocation(savedDebugLoc);
    }

void LLVMBackend::EmitOwnDerefGuard(llvm::Value* storage, llvm::Value* loadedPtr, size_t useLine, size_t useCol)
{
        if (!sanitizeOwnership_ || loadedPtr == nullptr) return;
        if (!loadedPtr->getType()->isPointerTy()) return;
        llvm::Function* trapFn = GetFunction("__cflat_own_trap");
        if (trapFn == nullptr) return;  // shim not linked; nothing to call

        // An origin slot exists only for a tracked owning local; its value is the move site (or 0).
        llvm::Value* originSlot = nullptr;
        if (storage != nullptr)
        {
            auto it = ownOriginSlots_.find(storage);
            if (it != ownOriginSlots_.end()) originSlot = it->second;
        }

        auto* isNull = builder->CreateICmpEQ(loadedPtr,
            llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(loadedPtr->getType())), "own_null");
        llvm::Function* fn = builder->GetInsertBlock()->getParent();
        auto* trapBB = llvm::BasicBlock::Create(*context, "own_trap", fn);
        auto* contBB = llvm::BasicBlock::Create(*context, "own_cont", fn);
        builder->CreateCondBr(isNull, trapBB, contBB);

        builder->SetInsertPoint(trapBB);
        llvm::Value* originLine = builder->getInt32(0);
        llvm::Value* originCol  = builder->getInt32(0);
        if (originSlot != nullptr)
        {
            auto* origin = builder->CreateLoad(builder->getInt64Ty(), originSlot, "own_origin_v");
            originLine = builder->CreateTrunc(builder->CreateLShr(origin, builder->getInt64(32)), builder->getInt32Ty());
            originCol  = builder->CreateTrunc(builder->CreateAnd(origin, builder->getInt64(0xffffffff)), builder->getInt32Ty());
        }
        builder->CreateCall(trapFn->getFunctionType(), trapFn,
            { builder->getInt32((uint32_t)useLine), builder->getInt32((uint32_t)useCol), originLine, originCol });
        builder->CreateBr(contBB);  // trap aborts; keep the IR well-formed
        builder->SetInsertPoint(contBB);
    }

void LLVMBackend::RequestStaticLocalStorage(const std::string& varName, const std::string& typeName)
{
        pendingStaticLocalName_ = varName;
        pendingStaticLocalType_ = typeName;
        auto* bb = builder->GetInsertBlock();
        pendingStaticLocalFn_ = bb != nullptr ? bb->getParent() : nullptr;
        pendingStaticLocalDepth_ = stackNamedVariable.size();
    }

void LLVMBackend::ClearStaticLocalRequest()
{
        pendingStaticLocalName_.clear();
        pendingStaticLocalType_.clear();
        pendingStaticLocalFn_ = nullptr;
        pendingStaticLocalDepth_ = 0;
    }

// The declaration that asked for static storage is the only one allowed to take it: same name,
// same type, same enclosing function, same scope depth.
bool LLVMBackend::MatchesStaticLocalRequest(const TypeAndValue& typeValue) const
{
        if (pendingStaticLocalName_.empty()) return false;
        if (pendingStaticLocalName_ != typeValue.VariableName) return false;
        if (pendingStaticLocalType_ != typeValue.TypeName) return false;
        if (pendingStaticLocalDepth_ != stackNamedVariable.size()) return false;
        auto* bb = builder->GetInsertBlock();
        return pendingStaticLocalFn_ == (bb != nullptr ? bb->getParent() : nullptr);
    }

LLVMBackend::NamedVariable& LLVMBackend::GetOrCreateStackVariable(const std::string& name)
{
        auto& variables = stackNamedVariable.back().namedVariable;
        auto [it, inserted] = variables.try_emplace(name);
        if (inserted)
            it->second.DeclSequence = it->second.BindOrder = nextDeclSequence++;
        return it->second;
    }

void LLVMBackend::RegisterFunctionArgument(const std::string& name, NamedVariable namedVar)
{
        namedVar.DeclSequence = namedVar.BindOrder = nextDeclSequence++;
        namedVar.DeclarationScopeDepth = stackNamedVariable.size();
        namedVar.DeclarationBlock = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        if (namedVar.Storage != nullptr) RecordLocalScopeDepth(namedVar.Storage);
        if (namedVar.TypeAndValue.IsMove && namedVar.TypeAndValue.Pointer && namedVar.Storage != nullptr
            && !namedVar.TypeAndValue.IsInterface && !namedVar.TypeAndValue.IsFunctionPointer)
            rawOwnerSlots_.push_back({ namedVar.Storage, nullptr, stackNamedVariable.size() });
        stackNamedVariable.back().functionArgument[name] = std::move(namedVar);
}

void LLVMBackend::SetStackVariable(const std::string& name, NamedVariable namedVar)
{
        auto& slot = GetOrCreateStackVariable(name);
        const uint64_t sequence = slot.DeclSequence;
        const uint64_t bindOrder = slot.BindOrder;
        slot = std::move(namedVar);
        slot.DeclSequence = sequence;
        slot.BindOrder = bindOrder;
        if (slot.DeclarationBlock == nullptr)
        {
            slot.DeclarationScopeDepth = stackNamedVariable.size();
            slot.DeclarationBlock = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        }
    }

llvm::Value* LLVMBackend::CreateLocalVariable(const TypeAndValue& typeValue, llvm::Type* autoType, llvm::Value* arraySize, size_t line, uint64_t userAlign, llvm::Value* targetStorage)
{
        // No enclosing scope means a file-scope declaration reached the local path (a stale
        // global_scope). back() on the empty scope stack is UB - diagnose instead of corrupting.
        if (stackNamedVariable.empty())
            LogError(std::format("internal: local variable '{}' declared with no enclosing scope",
                                 typeValue.VariableName));

        if (!typeValue.Pointer)
            RecordInterfaceMaterialization(typeValue.TypeName, "the type of a local variable");

        if (!typeValue.Pointer) RequestDeferredCxxPointerPointee(typeValue.TypeName);  // layout consumer
        auto type = GetType(typeValue, autoType);
        // An unsized opaque shell has no by-value layout. The shell may come from C interop,
        // a forward declaration, or a declaration whose body was abandoned after an expected
        // error, so this site must describe the mechanism rather than guess at its provenance.
        // A fixed array of the shell (`T[2]`, `T[2][2]`) is just as unsized as the shell itself.
        llvm::Type* storageElement = type;
        while (auto* arrayTy = llvm::dyn_cast_or_null<llvm::ArrayType>(storageElement))
            storageElement = arrayTy->getElementType();
        if (!typeValue.Pointer && storageElement != nullptr && storageElement->isStructTy()
            && !storageElement->isSized())
        {
            // A C++ class left as a shell on purpose names its own reason first.
            if (!RejectUnsizedCxxLayout(type) && !RejectUnsupportedCxxLayout(typeValue.TypeName))
                LogError(std::format(
                    "type '{}' is incomplete here (its layout is not available at this point); "
                    "it can only be used through a pointer", SpellType(*this, typeValue)));
            type = builder->getInt8Ty();  // sized placeholder; the error already aborts the compile
        }
        // `auto x = *base` or a by-value parameter of an abstract class: clang refuses the object,
        // and its copied vtable calls the pure virtual at run time.
        else if (!typeValue.Pointer && !typeValue.IsAlias && storageElement != nullptr
                 && storageElement->isStructTy())
            RejectAbstractCxxClass(typeValue.TypeName, "declare a local of");
        // GetType returns [N x T] for fixed-size arrays; passing N again as element-count
        // would allocate N x [N x T] - an N x N over-allocation (int[1024] -> 4MB not 4KB).
        if (typeValue.ConstArraySize > 0)
            arraySize = nullptr;
        // Effective alignment: max(decl-level alignas, struct-level alignas, ABI).
        uint64_t effAlign = GetEffectiveAlignmentForType(typeValue.TypeName, type);
        if (userAlign > effAlign) effAlign = userAlign;

        // `static` local: storage is an internal module global (program lifetime), not an alloca.
        // The declaration path already opened the run-once guard around the initializer.
        if (MatchesStaticLocalRequest(typeValue))
        {
            ClearStaticLocalRequest();
            // A run-time length has no meaning for storage created once at module scope; rejecting
            // beats emitting a mis-sized global (which fails module verification downstream).
            if (arraySize != nullptr)
                LogError(std::format(
                    "a 'static' local array must have a compile-time constant length; '{}' is sized "
                    "by a run-time value, which cannot be given program lifetime", typeValue.VariableName));
            std::string owner;
            if (auto* bb = builder->GetInsertBlock(); bb != nullptr && bb->getParent() != nullptr)
                owner = bb->getParent()->getName().str();
            // LLVM uniquifies a repeated name, so two same-named statics in one function (or in
            // separate blocks) still get distinct storage.
            auto* gv = new llvm::GlobalVariable(
                *module, type, false, llvm::GlobalValue::InternalLinkage,
                llvm::Constant::getNullValue(type), owner + ".static." + typeValue.VariableName);
            if (effAlign > 0) gv->setAlignment(llvm::Align(effAlign));
            auto& staticVariable = GetOrCreateStackVariable(typeValue.VariableName);
            staticVariable.Storage = gv;
            staticVariable.TypeAndValue = typeValue;
            staticVariable.BaseType = type;
            staticVariable.IsStaticLocal = true;
            if (typeValue.Pointer && typeValue.ConstArraySize == 0
                && !typeValue.IsFunctionPointer && !typeValue.IsInterface
                && !typeValue.IsInterfacePointer)
            {
                staticVariable.RawArrayLengthStorage = new llvm::GlobalVariable(
                    *module, builder->getInt64Ty(), false, llvm::GlobalValue::InternalLinkage,
                    builder->getInt64(-1), gv->getName() + ".raw_array_count");
                staticVariable.PointeeRawArrayLengthStorage = new llvm::GlobalVariable(
                    *module, builder->getInt64Ty(), false, llvm::GlobalValue::InternalLinkage,
                    builder->getInt64(-1), gv->getName() + ".pointee_raw_array_count");
            }
            RecordMoveGenBind(typeValue.VariableName);
            if (symbolSink_ && !typeValue.VariableName.empty())
                symbolSink_->RegisterVariable(typeValue.VariableName, typeValue.TypeName,
                                              GetSourceFilePath(), (int)line, 0,
                                              SpellTypeForSymbolDump(*this, typeValue));
            CreateOwnOriginSlot(gv);
            if (diBuilder && diFile && !typeValue.VariableName.empty())
            {
                llvm::DIFile* gvFile = GetDIFileForCurrentSource();
                if (!gvFile) gvFile = diFile;
                pendingGlobalDI_.push_back({gv, typeValue, gvFile, (unsigned)line,
                    currentSubprogram, true});
            }
            return gv;
        }
        // Only annotate when above the natural ABI alignment - otherwise LLVM's
        // default is already correct and we avoid noisy IR.
        uint64_t abiAlign = (type && type->isSized())
            ? module->getDataLayout().getABITypeAlign(type).value() : 0;
        uint64_t allocaAlign = (effAlign > abiAlign) ? effAlign : 0;
        auto alloc = targetStorage != nullptr
            ? targetStorage : AllocaAtEntry(type, arraySize, typeValue.VariableName, allocaAlign);
        auto& namedVariable = GetOrCreateStackVariable(typeValue.VariableName);
        namedVariable.Storage = alloc;
        namedVariable.TypeAndValue = typeValue;
        namedVariable.BaseType = type;
        namedVariable.DeclarationScopeDepth = stackNamedVariable.size();
        localScopeDepth_[alloc] = namedVariable.DeclarationScopeDepth;
        namedVariable.DeclarationBlock = builder->GetInsertBlock();
        if (typeValue.Pointer && typeValue.ConstArraySize == 0
            && !typeValue.IsFunctionPointer && !typeValue.IsInterface
            && !typeValue.IsInterfacePointer)
        {
            namedVariable.RawArrayLengthStorage =
                AllocaAtEntry(builder->getInt64Ty(), nullptr,
                              typeValue.VariableName + ".raw_array_count");
            builder->CreateStore(builder->getInt64(-1), namedVariable.RawArrayLengthStorage);
            namedVariable.PointeeRawArrayLengthStorage =
                AllocaAtEntry(builder->getInt64Ty(), nullptr,
                              typeValue.VariableName + ".pointee_raw_array_count");
            builder->CreateStore(builder->getInt64(-1), namedVariable.PointeeRawArrayLengthStorage);
            // `unique T*` keeps its own compile-time ownership and drop-old; it never holds `&x`.
            if (typeValue.IsArrayView || !typeValue.IsUnique)
            {
                namedVariable.OwnFlag = AllocaAtEntry(
                    builder->getInt1Ty(), nullptr, typeValue.VariableName + ".owns");
                namedVariable.RarePtrs.mut().OwnFlagInit =
                    builder->CreateStore(builder->getInt1(false), namedVariable.OwnFlag);
            }
            rawOwnerSlots_.push_back({ alloc, namedVariable.OwnFlag, namedVariable.DeclarationScopeDepth });
        }
        else if (!typeValue.Pointer && typeValue.ConstArraySize == 0 && IsCoreUniqueType(typeValue.TypeName))
            rawOwnerSlots_.push_back({ alloc, nullptr, namedVariable.DeclarationScopeDepth });
        RecordMoveGenBind(typeValue.VariableName); // fresh local binding
        // --sanitize=ownership (M1): give every pointer local a zero-initialized move-origin slot.
        if (typeValue.Pointer)
            CreateOwnOriginSlot(alloc);



        if (symbolSink_ && !typeValue.VariableName.empty() && !declaringHiddenLocal_)
            symbolSink_->RegisterVariable(typeValue.VariableName, typeValue.TypeName,
                                          GetSourceFilePath(), (int)line, 0,
                                          SpellTypeForSymbolDump(*this, typeValue));

        if (diBuilder && currentSubprogram && (unsigned)line > 0 && !declaringHiddenLocal_)
        {
            auto diType = GetDIType(typeValue);
            llvm::DIFile* locFile = currentSubprogram->getFile();
            if (!locFile) locFile = diFile;
            auto diVar = diBuilder->createAutoVariable(currentSubprogram, typeValue.VariableName, locFile, (unsigned)line, diType);
            diBuilder->insertDeclare(alloc, diVar, diBuilder->createExpression(),
                llvm::DILocation::get(*context, (unsigned)line, 0, currentSubprogram),
                builder->GetInsertBlock());
        }

        return alloc;
    }

void LLVMBackend::RegisterPrimaryVariable(const TypeAndValue& typeValue, llvm::Value* value)
{
        auto& namedVariable = GetOrCreateStackVariable(typeValue.VariableName);
        namedVariable.Primary = value;
        namedVariable.Storage = nullptr;
        namedVariable.TypeAndValue = typeValue;
        namedVariable.BaseType = value->getType();
        RecordMoveGenBind(typeValue.VariableName); // fresh inlined-param binding

        if (symbolSink_ && !typeValue.VariableName.empty())
            symbolSink_->RegisterVariable(typeValue.VariableName, typeValue.TypeName,
                                          SpellTypeForSymbolDump(*this, typeValue));
    }

llvm::AllocaInst* LLVMBackend::CreateAlloca(llvm::Type* type)
{
        return AllocaAtEntry(type, nullptr);
    }

void LLVMBackend::RegisterThisPointer(const TypeAndValue& tv, llvm::Value* storage, llvm::Type* baseType)
{
        NamedVariable namedVar;
        if (!stackNamedVariable.empty())
            if (auto it = stackNamedVariable.back().functionArgument.find(tv.VariableName);
                it != stackNamedVariable.back().functionArgument.end())
                namedVar = it->second;
        namedVar.TypeAndValue = tv;
        namedVar.BaseType = baseType;
        namedVar.Primary = nullptr;
        namedVar.Storage = storage;
        RegisterFunctionArgument(tv.VariableName, namedVar);

        // Also register under "this" so `this->field` resolves correctly.
        // Primary=storage makes LoadNamedVariable return the pointer, not load through it.
        NamedVariable thisVar = namedVar;
        thisVar.TypeAndValue.VariableName = "this";
        thisVar.Primary = storage;
        thisVar.Storage = nullptr;
        RegisterFunctionArgument("this", thisVar);
}

llvm::Value* LLVMBackend::CreateIncrement(llvm::Value* destination, int amount, llvm::Type* elemType,
                                          llvm::Type* loadType)
{
        // A union member's Storage is the whole union, and a loaded address has opaque `ptr` type;
        // both need the declared value type instead of inferring it from the storage operand.
        llvm::LoadInst* loadInst = loadType ? CreateLoad(loadType, destination) : CreateLoad(destination);

        if (loadInst->getType()->isPointerTy())
        {
            // Pointer increment/decrement: step by elemType-sized strides (C semantics).
            // Fall back to i8 (byte stride) only when element type is unknown.
            auto* stepTy = elemType ? elemType : builder->getInt8Ty();
            // getSigned, not get: `amount` is a signed int and get() takes uint64_t, so a
            // decrement would widen to 0xFFFF... and fail LLVM 23's APInt bit-width check.
            auto* step = llvm::ConstantInt::getSigned(builder->getInt64Ty(), amount);
            auto* newPtr = builder->CreateGEP(stepTy, loadInst, step, "ptrinc");
            return builder->CreateStore(newPtr, destination);
        }

        llvm::Value* newValue = nullptr;
        llvm::Type* arithmeticType = loadInst->getType();
        llvm::FixedVectorType* vectorType = llvm::dyn_cast<llvm::FixedVectorType>(arithmeticType);
        if (vectorType != nullptr)
        {
            arithmeticType = vectorType->getElementType();
            if (arithmeticType->isIntegerTy(1))
            {
                LogError(amount < 0
                             ? "'--' is not allowed on a simd<bool, N> mask"
                             : "'++' is not allowed on a simd<bool, N> mask");
                return nullptr;
            }
        }
        if (arithmeticType->isFloatingPointTy())
        {
            const auto magnitude = amount < 0 ? -static_cast<int64_t>(amount) : amount;
            auto* intValue = llvm::ConstantInt::get(builder->getInt64Ty(), magnitude, true);
            llvm::Constant* value = ConvertIntegerConstantToFloatingPoint(
                intValue, arithmeticType, false);
            if (vectorType != nullptr)
                value = llvm::cast<llvm::Constant>(builder->CreateVectorSplat(
                    vectorType->getElementCount(), value));
            newValue = CreateOperation(amount < 0 ? Operation::Subtract : Operation::Add, loadInst, value);
        }
        else
        {
            llvm::Constant* value = llvm::ConstantInt::getSigned(arithmeticType, amount);
            if (vectorType != nullptr)
                value = llvm::cast<llvm::Constant>(builder->CreateVectorSplat(
                    vectorType->getElementCount(), value));
            newValue = CreateOperation(Operation::Add, loadInst, value);
        }
        return builder->CreateStore(newValue, destination);
    }

llvm::Value* LLVMBackend::CreateInsertValue(llvm::Value* structInstance, llvm::Value* newValue, unsigned int index)
{
        return builder->CreateInsertValue(structInstance, newValue, index);
    }

llvm::Value* LLVMBackend::CreateStructGEP(llvm::Type* structType, llvm::Value* structAlloc, unsigned int index, const std::string& variableName)
{
        // LLVM 18 opaque pointer mode: ConstantFolder folds GlobalVariable GEPs into ConstantExpr,
        // which calls ConstantExpr::getCast with an invalid type combination and asserts. Insert directly.
        if (llvm::isa<llvm::GlobalVariable>(structAlloc))
        {
            llvm::Value* idxs[] = { builder->getInt32(0), builder->getInt32(index) };
            auto* gep = llvm::GetElementPtrInst::CreateInBounds(structType, structAlloc, idxs);
            builder->Insert(gep, variableName);
            return gep;
        }
        return builder->CreateStructGEP(structType, structAlloc, index, variableName);
}

llvm::Value* LLVMBackend::CreateCxxFieldGEP(const StructData& data, llvm::Value* object,
                                             unsigned index, std::string name)
{
        return CreateCxxFieldGEP(*builder, data, object, index, std::move(name));
}

llvm::Value* LLVMBackend::CreateCxxFieldGEP(llvm::IRBuilder<>& irBuilder, const StructData& data,
                                             llvm::Value* object, unsigned index, const std::string& name)
{
        // Keep mutability on the field address after constness propagates from its receiver.
        auto markMutableField = [&](llvm::GetElementPtrInst* gep) {
            if (index < data.StructFields.size() && data.StructFields[index].IsCxxMutableField)
                gep->setMetadata("cflat.cxx.mutablefield", llvm::MDNode::get(*context, {}));
            return gep;
        };
        if (data.IsUnion && !data.CxxOffsetLayout && data.StructType->hasName()
            && cxxRecords_.count(data.StructType->getName().str()) != 0)
        {
            llvm::Value* idxs[] = { irBuilder.getInt64(0) };
            auto* gep = llvm::GetElementPtrInst::CreateInBounds(irBuilder.getInt8Ty(), object, idxs);
            irBuilder.Insert(gep, name);
            return markMutableField(gep);
        }
        if (!data.CxxOffsetLayout || index >= data.CxxFieldOffsets.size())
        {
            if (llvm::isa<llvm::GlobalVariable>(object))
            {
                llvm::Value* idxs[] = { irBuilder.getInt32(0), irBuilder.getInt32(index) };
                auto* gep = llvm::GetElementPtrInst::CreateInBounds(data.StructType, object, idxs);
                irBuilder.Insert(gep, name);
                return markMutableField(gep);
            }
            return markMutableField(llvm::cast<llvm::GetElementPtrInst>(
                irBuilder.CreateStructGEP(data.StructType, object, index, name)));
        }
        llvm::GetElementPtrInst* gep = nullptr;
        if (llvm::isa<llvm::GlobalVariable>(object))
        {
            // Keep the explicit instruction form used by CreateStructGEP: folding a global
            // field address into a ConstantExpr can assert in opaque-pointer mode.
            llvm::Value* idxs[] = { irBuilder.getInt64(data.CxxFieldOffsets[index]) };
            auto* inst = llvm::GetElementPtrInst::CreateInBounds(irBuilder.getInt8Ty(), object, idxs);
            irBuilder.Insert(inst, name);
            gep = inst;
        }
        else
            gep = llvm::cast<llvm::GetElementPtrInst>(irBuilder.CreateInBoundsGEP(
                irBuilder.getInt8Ty(), object, irBuilder.getInt64(data.CxxFieldOffsets[index]), name));
        llvm::Metadata* operands[] = {
            llvm::MDString::get(*context, data.StructType->getName()),
            llvm::ConstantAsMetadata::get(builder->getInt32(index))
        };
        gep->setMetadata("cflat.cxx.field", llvm::MDNode::get(*context, operands));
        return markMutableField(gep);
}

/*
 * The storage a C++ `const T&` / `T *const &` produced: a call whose return type is a const
 * reference (its ConstMask), or a load of a C++ class's const-reference member.
 */
bool LLVMBackend::IsCxxConstReferent(llvm::Value* destination) const
{
        if (destination == nullptr) return false;
        const llvm::Value* object = llvm::getUnderlyingObject(destination);
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(object))
        {
            const llvm::Function* callee = call->getCalledFunction();
            if (callee != nullptr)
            {
                if (auto known = constRefReturnCache_.find(callee); known != constRefReturnCache_.end())
                    return known->second;
                const FunctionSymbol* symbol = FindSymbolForFunction(callee);
                if (symbol == nullptr) return false;     // not cached: may register later
                const bool constRef = symbol->IsCxx && symbol->ReturnType.CxxConstRef();
                constRefReturnCache_.emplace(callee, constRef);
                return constRef;
            }
            const TypeAndValue* calledType = nullptr;
            const llvm::Value* called = call->getCalledOperand()->stripPointerCasts();
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(called))
            {
                const llvm::Value* slot = load->getPointerOperand();
                calledType = FindDeclaredTypeAndValueForStorage(slot);
                if (calledType == nullptr) calledType = FindDeclaredFieldTypeAndValueForStorage(slot);
            }
            if (calledType == nullptr || !calledType->IsFunctionPointer
                || calledType->FuncPtrReturnConstMask <= 0)
                return false;
            const uint32_t mask = static_cast<uint32_t>(calledType->FuncPtrReturnConstMask);
            return calledType->FuncPtrReturnPointer
                ? IsCxxRecord(calledType->Rare.get().FuncPtrReturnTypeName) && (mask & 1) != 0
                : calledType->FuncPtrReturnAlias && (mask & 1) != 0;
        }
        auto* load = llvm::dyn_cast<llvm::LoadInst>(object);
        auto* gep = load != nullptr ? llvm::dyn_cast<llvm::GEPOperator>(load->getPointerOperand()) : nullptr;
        if (gep == nullptr) return false;
        const TypeAndValue* field = FindDeclaredFieldTypeAndValueForStorage(gep);
        std::string owner;
        if (field == nullptr)
        {
            auto* structType = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
            auto* index = gep->getNumIndices() == 2
                ? llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(2)) : nullptr;
            if (structType == nullptr || !structType->hasName() || index == nullptr) return false;
            owner = structType->getName().str();
            field = FindDeclaredFieldOfStructType(structType, index->getZExtValue());
        }
        else if (auto* inst = llvm::dyn_cast<llvm::Instruction>(gep))
            if (const llvm::MDNode* md = inst->getMetadata("cflat.cxx.field"); md != nullptr && md->getNumOperands() == 2)
                if (auto* name = llvm::dyn_cast<llvm::MDString>(md->getOperand(0))) owner = name->getString().str();
        if (auto* structType = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
            owner.empty() && structType != nullptr && structType->hasName())
            owner = structType->getName().str();
        return field != nullptr && field->CxxConstRef() && IsCxxRecord(owner);
}

void LLVMBackend::MarkCxxConstGlobal(llvm::GlobalVariable* global)
{
        if (global != nullptr) cxxHeaderGlobalSymbols_.insert(global->getName().str());
}

const LLVMBackend::TypeAndValue* LLVMBackend::GlobalTypeOf(const llvm::GlobalVariable* global) const
{
        if (global == nullptr) return nullptr;
        if (auto known = globalTypeCache_.find(global); known != globalTypeCache_.end()) return known->second;
        const TypeAndValue* found = nullptr;
        const std::string symbol = global->getName().str();
        if (auto direct = globalNamedVariable.find(symbol);
            direct != globalNamedVariable.end() && direct->second == global)
        {
            if (auto tv = globalVariableTypes.find(symbol); tv != globalVariableTypes.end()) found = &tv->second;
        }
        else
            for (const auto& [varName, slot] : globalNamedVariable)
                if (slot == global)
                    if (auto tv = globalVariableTypes.find(varName); tv != globalVariableTypes.end())
                    {
                        found = &tv->second;
                        break;
                    }
        if (found != nullptr) globalTypeCache_.emplace(global, found);
        return found;
}

bool LLVMBackend::IsConstHeaderGlobal(const llvm::GlobalVariable* global) const
{
        if (global == nullptr) return false;
        const std::string symbol = global->getName().str();
        // A folded C++ const object emitted under its mangled symbol (MSVC) answers for its shadow.
        if (cGlobalSymbols_.count(symbol) == 0 && cxxHeaderGlobalSymbols_.count(symbol) == 0)
            if (auto folded = cxxFoldedObjectShadows_.find(global);
                folded != cxxFoldedObjectShadows_.end() && folded->second != global)
                return IsConstHeaderGlobal(folded->second);
        if (cGlobalSymbols_.count(symbol) == 0 && cxxHeaderGlobalSymbols_.count(symbol) == 0) return false;
        const TypeAndValue* tv = GlobalTypeOf(global);
        return tv != nullptr && tv->IsConstObject();
}

bool LLVMBackend::IsCxxMutableFieldAccess(llvm::Value* fieldAddress) const
{
        // A declared const field blocks mutable ancestors; the nearest mutable field otherwise wins.
        llvm::Value* current = fieldAddress;
        while (auto* inst = llvm::dyn_cast_or_null<llvm::Instruction>(current))
        {
            const TypeAndValue* field = FindDeclaredFieldTypeAndValueForStorage(current);
            if (field != nullptr && field->IsConstObject()) return false;
            if (inst->getMetadata("cflat.cxx.mutablefield") != nullptr) return true;
            if (field != nullptr && field->IsCxxMutableField) return true;
            auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst);
            if (gep == nullptr) break;
            current = gep->getPointerOperand();
            if (llvm::isa<llvm::LoadInst>(current)) break;
        }
        return false;
}

int LLVMBackend::CxxConstReceiverKind(const NamedVariable& receiver) const
{
        const TypeAndValue& t = receiver.TypeAndValue;
        if (t.IsCxxMutableField && !t.IsCxxRefToPointer && !t.CxxConstRef())
        {
            // A mutable POINTER field makes the pointer writable, never its const pointee.
            const TypeAndValue* field = FindDeclaredFieldTypeAndValueForStorage(receiver.Storage);
            const bool pointerField = field != nullptr && field->Pointer;
            if (!t.PointeeConstBit() || (field != nullptr && !pointerField)) return 0;
        }
        const bool functionPointer = t.IsFunctionPointer
        || (receiver.HasOriginalArgumentType && receiver.OriginalArgumentType.get().IsFunctionPointer);
        if (receiver.IsTopLevelConst && (!t.Pointer || functionPointer)) return 1;
        if (IsCxxFoldedConstObject(receiver)) return 2;
        for (llvm::Value* v : { receiver.Storage, receiver.Primary })
        {
            if (v == nullptr || !v->getType()->isPointerTy()) continue;
            if (receiver.TypeAndValue.Rare.get().ParentVariableName.empty())
            {
                if (IsCxxConstReferent(v)) return 3;
                auto* global = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(v));
                // A mutable field of a const global is writable: the field access decides.
                if (IsConstHeaderGlobal(global) && !IsCxxMutableFieldAccess(v)) return 2;
            }
        }
        // An object stored by value inside const storage (a const field, an element or field of a
        // const object, the pointee of a pointer to const): the ConstMask of what declared it.
        // The object's address: a pointer-shaped receiver's value, else its storage.
        llvm::Value* object = t.IsCxxRefToPointer || t.IsFunctionPointer ? nullptr
            : t.Pointer ? (t.ValuePointerDepth() == 1 ? receiver.Primary : nullptr) : receiver.Storage;
        if (object != nullptr && object->getType()->isPointerTy())
        {
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(object));
                IsConstHeaderGlobal(global) && !receiver.TypeAndValue.Rare.get().ParentVariableName.empty()
                && !IsCxxMutableFieldAccess(object))
                return 1;
            if (FindConstWriteCause(object).Kind != ConstWriteCause::CauseKind::None)
                return 1;
        }
        if (t.PointeeConstBit() && !t.IsFunctionPointer) return 1;
        if (t.CxxConstRef() && !t.Pointer && !t.IsCxxRefToPointer) return 1;
        if (IsCxxConstClassObject(t)) return 1;
        return 0;
}

bool LLVMBackend::IsCConstObjectArgument(const NamedVariable& arg, std::string* objectName,
                                         bool* storageAddress) const
{
        if (storageAddress != nullptr) *storageAddress = false;
        // The address of a const global (array decay, `&k`); a pointer loaded from a const pointer
        // global is not, its pointee is writable.
        if (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy())
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(arg.Primary));
                IsConstHeaderGlobal(global))
            {
                if (objectName != nullptr) *objectName = global->getName().str();
                if (storageAddress != nullptr) *storageAddress = true;
                return true;
            }
        if (!(arg.TypeAndValue.PointeeConstBit() && arg.TypeAndValue.Pointer)) return false;
        // A pointer whose pointee is const (`const int *` global): name the global it was loaded from.
        if (objectName != nullptr)
            for (llvm::Value* v : { arg.Storage, arg.Primary })
            {
                if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(v)) v = load->getPointerOperand();
                if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(v))
                {
                    *objectName = global->getName().str();
                    break;
                }
            }
        return true;
}

bool LLVMBackend::IsCConstGlobalObject(const NamedVariable& arg) const
{
        for (llvm::Value* v : { arg.Storage, arg.Primary })
            if (v != nullptr)
                if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(v));
                    global != nullptr && cGlobalSymbols_.count(global->getName().str()) != 0)
                    return true;
        return false;
}

int LLVMBackend::CxxReceiverCv(const NamedVariable& receiver) const
{
        int cv = CxxConstReceiverKind(receiver) != 0 ? 1 : 0;
        if (receiver.TypeAndValue.IsCxxPointeeVolatile
            && !receiver.TypeAndValue.IsFunctionPointer)
            cv |= 2;
        return cv;
}

int LLVMBackend::CxxOperandObjectCv(const NamedVariable& operand) const
{
        const TypeAndValue& t = operand.TypeAndValue;
        if (!IsCxxRecord(t.TypeName) || (t.Pointer && !t.IsCxxRef())) return 0;
        return CxxReceiverCv(operand) | (t.CxxConstRef() ? 1 : 0);
}

bool LLVMBackend::IsCxxObjectRvalue(const NamedVariable& receiver) const
{
        // `move a[i]` / `move p->f` keep the element in place; the explicit move still makes it an xvalue.
        if (receiver.IsExplicitMove) return true;
        if (receiver.FieldPathThroughPointer || receiver.CxxLvalueReceiver) return false;
        // A unary operator on a call result: the front end decided the category (an xvalue `T&&` stays
        // a pointer-shaped object, so the Storage test below would call it an lvalue).
        if (receiver.IsCxxUnaryOperatorReceiver && receiver.CxxLvalueKind == 2 && receiver.IsRvalue)
            return true;
        if (receiver.TypeAndValue.Pointer && !receiver.TypeAndValue.IsFunctionPointer
            && !receiver.TypeAndValue.IsRvalueRef
            && IsCxxRecord(receiver.TypeAndValue.TypeName))
        {
            // A C++ record value return can keep pointer-shaped storage when its ABI type is
            // imported lazily; an unnamed non-reference result still denotes a temporary.
            if (receiver.CallerName.empty() && receiver.Storage == nullptr
                && !receiver.TypeAndValue.IsAlias
                && !receiver.TypeAndValue.IsCxxRefToPointer)
                return true;
            return false;
        }
        return IsCxxRvalueReferenceArgument(receiver);
}

unsigned LLVMBackend::CxxFieldElementIndex(const StructData& data, unsigned index) const
{
        if (!data.CxxOffsetLayout || index >= data.CxxFieldElements.size()) return index;
        return data.CxxFieldElements[index];
}

llvm::Value* LLVMBackend::CreateGEP(llvm::Type* type, llvm::Value* ptr, llvm::Value* offset, const std::string& name)
{
        TouchWaitingLayout(type);
        return builder->CreateGEP(type, ptr, offset, name);
    }

llvm::Value* LLVMBackend::CreateExtractValue(llvm::Value* structInstance, unsigned int index)
{
        return builder->CreateExtractValue(structInstance, index);
    }

llvm::StoreInst* LLVMBackend::CreateAssignment(llvm::Value* value, llvm::Value* destination, bool srcIsUnsigned, llvm::Type* explicitDestType, bool destUnsigned, bool destIsArrayView)
{
        auto destType = explicitDestType ? explicitDestType : GetTypeFromStorage(destination);
        if (destIsArrayView && destType->isPointerTy())
            if (auto* constant = llvm::dyn_cast<llvm::Constant>(value); constant != nullptr && constant->isNullValue())
                value = llvm::Constant::getNullValue(destType);
        if (destType == builder->getInt1Ty())
        {
            // A class with an IMPLICIT 'operator bool' (a std::vector<bool> element proxy)
            // converts here too - the same conversion the condition path applies.
            TypeAndValue boolDest;
            boolDest.TypeName = "bool";
            // `bool b = mk();` keeps only the truth value: the owner is freed after the statement.
            RegisterTestedOwner(value);
            if (auto* converted = ConvertViaImplicitConversionOperator(value, boolDest))
                value = converted;
            // Same truth test as an explicit '(bool)' cast: a float or pointer source needs its
            // own zero, and an integer one tests non-zero rather than keeping bit 0.
            value = CoerceToBoolCondition(value, false);
        }
        else
        {
            auto* destinationRecord = llvm::dyn_cast_or_null<llvm::StructType>(destType);
            auto* sourceRecord = llvm::dyn_cast_or_null<llvm::StructType>(value->getType());
            if (destinationRecord != nullptr && sourceRecord != nullptr
                && destinationRecord->hasName() && sourceRecord->hasName())
            {
                const std::string targetName = destinationRecord->getName().str();
                const std::string sourceName = sourceRecord->getName().str();
                if (targetName != sourceName && IsCxxRecord(targetName)
                    && IsCxxRecord(sourceName) && HasImplicitClassConversionOperator(sourceName))
                {
                    NamedVariable source;
                    source.Primary = value;
                    source.BaseType = sourceRecord;
                    source.TypeAndValue.TypeName = sourceName;
                    source.Storage = StorageOfLoadedCxxObject(value);
                    std::string refusal;
                    const auto converted = ConvertThroughCxxConvertingCtor(
                        source, targetName, destination, refusal, /*directInit*/ false);
                    if (converted == CxxConvertingCtorResult::Converted) return nullptr;
                    if (converted == CxxConvertingCtorResult::Refused)
                        LogError(refusal);
                }
            }
            // When assigning a raw ptr (string literal) into a `string` struct variable,
            // wrap it into the { _ptr, _len } struct instead of attempting an invalid bitcast.
            auto* strTy = llvm::StructType::getTypeByName(*context, "string");
            if (strTy && destType == strTy && value->getType()->isPointerTy() && value->getType() != strTy)
            {
                value = WrapStringLiteralAsString(value);
            }
            else if (auto* dvt = llvm::dyn_cast<llvm::FixedVectorType>(destType);
                     dvt != nullptr && !value->getType()->isVectorTy()
                     && (value->getType()->isIntegerTy() || value->getType()->isFloatingPointTy()))
            {
                // Scalar into simd<T,N> storage: splat across the lanes, the same rule the
                // declaration initializer uses. The else arm below casts scalar-to-vector, a
                // bitcast that wrote the value into every EVEN lane and left the odd ones zero.
                value = SplatScalarToVectorType(value, dvt, srcIsUnsigned, destUnsigned);
            }
            else
            {
                // Upconvert handles integer widening with correct sign semantics (SExt for signed, ZExt for unsigned).
                // CreateCast handles all other conversions (truncation, int<->float, ptr<->int, etc.).
                RefuseImplicitFloatToInt(value, destType, destUnsigned);
                RefuseNarrowingBraceConstant(value, srcIsUnsigned, destType, destUnsigned);
                value = Upconvert(value, destType, srcIsUnsigned);
                if (value->getType() != destType)
                    value = CreateCast(value, destType, false, destUnsigned);
            }
        }
        return builder->CreateStore(value, destination);
    }

llvm::LoadInst* LLVMBackend::CreateLoad(llvm::Value* value)
{
        llvm::Type* type = GetTypeFromStorage(value);
        return builder->CreateLoad(type, value);
    }

llvm::LoadInst* LLVMBackend::CreateLoad(llvm::Type* type, llvm::Value* value)
{
        return builder->CreateLoad(type, value);
    }

llvm::Value* LLVMBackend::LoadArgStorage(const NamedVariable& arg)
{
        if (arg.Storage == nullptr)
            return nullptr;
        // An alias bound to a C++ function reference lvalue keeps the code address, not a slot.
        if (arg.CxxFunctionReferenceStorageIsCode)
            return arg.Storage;
        if (arg.RarePtrs.get().UnionFieldType)
            return CreateLoad(arg.RarePtrs.get().UnionFieldType, arg.Storage);
        // A non-pointer `alias` lvalue keeps the SOURCE SLOT in Storage (a call/GEP), so the
        // storage's own type is `ptr`, not the borrowed value's type. Load the declared value
        // type instead - otherwise a by-value argument (`x.copy()`, `twice(x)`) passes the
        // address where the callee expects the aggregate.
        if (arg.TypeAndValue.IsAlias && !arg.TypeAndValue.Pointer && arg.BaseType != nullptr
            && !arg.BaseType->isPointerTy()
            && !llvm::isa<llvm::AllocaInst>(arg.Storage)
            && !llvm::isa<llvm::GlobalVariable>(arg.Storage))
            return CreateLoad(arg.BaseType, arg.Storage);
        // A member receiver reached through a raw pointer has the pointee address in Storage,
        // not an alloca/GEP whose element type can be inferred. Use the resolved struct type;
        // opaque pointers otherwise make this load look like a char* and trigger string wrapping.
        if (!arg.TypeAndValue.Pointer && arg.BaseType != nullptr
            && !llvm::isa<llvm::AllocaInst>(arg.Storage)
            && !llvm::isa<llvm::GlobalVariable>(arg.Storage)
            && !llvm::isa<llvm::GetElementPtrInst>(arg.Storage))
            return CreateLoad(arg.BaseType, arg.Storage);
        // Element 0 of a global array folds to the global itself: its value type is the whole
        // array, so the declared element type decides the load.
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(arg.Storage);
            global != nullptr && !arg.TypeAndValue.Pointer && arg.BaseType != nullptr
            && global->getValueType()->isArrayTy() && arg.BaseType != global->getValueType()
            && !arg.BaseType->isArrayTy() && !arg.BaseType->isPointerTy())
            return CreateLoad(arg.BaseType, arg.Storage);
        return static_cast<llvm::Value*>(CreateLoad(arg.Storage));
    }

llvm::Value* LLVMBackend::Upconvert(llvm::Value* value, llvm::Value* destination, bool srcIsUnsigned) const
{
        auto destType = GetTypeFromStorage(destination);
        return Upconvert(value, destType, srcIsUnsigned);
    }

llvm::Value* LLVMBackend::Upconvert(llvm::Value* value, llvm::Type* destType, bool srcIsUnsigned) const
{
        auto srcType = value->getType();
        if (srcType->isIntegerTy() && destType->isIntegerTy())
        {
            auto targetSize = destType->getIntegerBitWidth();
            auto srcSize = srcType->getIntegerBitWidth();

            if (srcSize < targetSize)
            {
                // i1 (bool) and unsigned types zero-extend; signed types sign-extend
                if (srcSize == 1 || srcIsUnsigned)
                    return builder->CreateZExt(value, destType);
                return builder->CreateSExt(value, destType);
            }
        }
        else if (srcType->isFloatingPointTy() && destType->isFloatingPointTy())
        {
            auto targetSize = destType->getScalarSizeInBits();
            auto srcSize = srcType->getScalarSizeInBits();

            // Widening only (float -> double). Narrowing not handled here -
            // use a typed literal (0.0f) or explicit cast so types match.
            if (srcSize < targetSize)
                return builder->CreateFPExt(value, destType);
        }
        else if (srcType->isIntegerTy() && destType->isFloatingPointTy())
        {
            // bool (i1) is unsigned: true -> 1.0, never -1.0.
            srcIsUnsigned = srcIsUnsigned || srcType->isIntegerTy(1);
            if (auto* constInt = llvm::dyn_cast<llvm::ConstantInt>(value))
                return ConvertIntegerConstantToFloatingPoint(constInt, destType, srcIsUnsigned);
            return srcIsUnsigned ? builder->CreateUIToFP(value, destType)
                                 : builder->CreateSIToFP(value, destType);
        }
        else if (srcType->isIntegerTy() && destType->isPointerTy())
        {
            // Integer 0 assigned to a pointer field - produce a proper null/ptr constant.
            if (auto* constInt = llvm::dyn_cast<llvm::ConstantInt>(value))
            {
                if (constInt->isZero())
                    return llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(destType));
            }
            // Widen to pointer width with sign semantics before inttoptr (which
            // zero-extends), so a negative sentinel keeps its high bits.
            unsigned ptrBits = module->getDataLayout().getPointerSizeInBits();
            if (srcType->getIntegerBitWidth() < ptrBits)
            {
                auto* ptrInt = llvm::Type::getIntNTy(*context, ptrBits);
                value = (srcIsUnsigned || srcType->getIntegerBitWidth() == 1)
                    ? builder->CreateZExt(value, ptrInt)
                    : builder->CreateSExt(value, ptrInt);
            }
            return builder->CreateIntToPtr(value, destType);
        }

        return value;
    }

llvm::Value* LLVMBackend::PromoteToInt(llvm::Value* value, bool isUnsigned) const
{
        auto* type = value->getType();
        if (type->isIntegerTy())
        {
            unsigned width = type->getIntegerBitWidth();
            if (width == 8 || width == 16)
                return Upconvert(value, builder->getInt32Ty(), isUnsigned);
        }
        return value;
    }

int LLVMBackend::CompareUpconvert(llvm::Type* srcType, llvm::Type* destType) const
{
        // Null srcType (e.g. bare literal cast through operator overload, no TypeName): return -1
        // so caller reports "no overload matches" instead of segfaulting on null dereference.
        if (srcType == nullptr || destType == nullptr)
            return -1;

        if (srcType->isPointerTy() && destType->isPointerTy())
        {
            return 0;
        }
        if (srcType->isPointerTy() || destType->isPointerTy())
        {
            return -1;  // pointer vs non-pointer: incompatible
        }

        if (srcType->isIntegerTy() && destType->isIntegerTy())
        {
            auto targetSize = destType->getIntegerBitWidth();
            auto srcSize = srcType->getIntegerBitWidth();

            // upconvert is needed
            if (srcSize <= targetSize)
            {
                return targetSize - srcSize;
            }
        }
        else if (srcType->isFloatingPointTy() && destType->isFloatingPointTy())
        {
            auto targetSize = destType->getScalarSizeInBits();
            auto srcSize = srcType->getScalarSizeInBits();

            // upconvert is needed
            if (srcSize <= targetSize)
            {
                return targetSize - srcSize;
            }
        }

        return -1;
    }

llvm::Type* LLVMBackend::GetTypeFromStorage(llvm::Value* value) const
{
        llvm::Type* type = nullptr;

        if (auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(value);
            gep != nullptr && gep->getMetadata("cflat.cxx.field") != nullptr)
            if (const auto* field = FindDeclaredFieldTypeAndValueForStorage(value))
                return GetType(*field);

        if (auto* allocaInst = llvm::dyn_cast<llvm::AllocaInst>(value))
        {
            // If it's a direct alloca, we know the type it was created with
            type = allocaInst->getAllocatedType();
        }
        else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value))
        {
            // If it's a GEP (e.g., from CreateStructGEP), get the element type
            type = gep->getResultElementType();

            if (type == nullptr)
            {
                type = gep->getSourceElementType();
            }
        }
        else if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(value))
        {
            // If it's a global variable
            type = global->getValueType();
        }
        else
        {
            type = value->getType();
        }

        if (type == nullptr)
        {
            const std::string rawValueName = value->getName().str();
            std::string displayValueName = SpellFunctionSymbol(*this, rawValueName);
            if (displayValueName == rawValueName)
                displayValueName = SpellType(*this, TypeAndValue{ .TypeName = rawValueName });
            LogError(std::format("GetTypeFromStorage could not resolve type for value '{}'",
                                 displayValueName));
        }

        return type;
    }

std::string LLVMBackend::DescribeAggregateStorageShape(llvm::Type* type,
                                                     const std::string& elementTypeName)
{
        if (!llvm::isa_and_nonnull<llvm::ArrayType>(type))
            return "struct storage";
        std::string dims;
        while (auto* arrTy = llvm::dyn_cast<llvm::ArrayType>(type))
        {
            dims += std::format("[{}]", arrTy->getNumElements());
            type = arrTy->getElementType();
        }
        // A simd element keeps its own spelling: the caller's name is only the LANE type, so
        // without this an array of vectors reads as 'float[2]' instead of 'simd<float,4>[2]'.
        TypeAndValue elementType;
        elementType.TypeName = elementTypeName;
        std::string elemName = elementTypeName;
        if (auto* vecTy = llvm::dyn_cast<llvm::FixedVectorType>(type); vecTy != nullptr && !elemName.empty())
            elemName = std::format("simd<{},{}>", elemName, vecTy->getNumElements());
        if (!elemName.empty())
            return std::format("fixed array '{}{}'", elemName, dims);
        return std::format("fixed-array storage with dimensions {}", dims);
    }

std::string LLVMBackend::IntegerTypeSpelling(unsigned bits, bool isUnsigned)
{
        if (bits == 32 && !isUnsigned) return "int";
        return std::format("{}{}", isUnsigned ? 'u' : 'i', bits);
}

llvm::ConstantFP* LLVMBackend::ConvertIntegerConstantToFloatingPoint(
        const llvm::ConstantInt* value, llvm::Type* destType, bool srcIsUnsigned)
{
        if (value == nullptr || destType == nullptr || !destType->isFloatingPointTy())
            return nullptr;
        llvm::APFloat converted(destType->getFltSemantics());
        converted.convertFromAPInt(value->getValue(),
            !(srcIsUnsigned || value->getType()->isIntegerTy(1)),
            llvm::APFloat::rmNearestTiesToEven);
        return llvm::ConstantFP::get(destType->getContext(), converted);
}

// T151: every implicit floating -> integer store lands here (decl init, '=', compound, element,
// field, global, bitfield, C++ conversion operator). Bool is a truth test and stays legal.
void LLVMBackend::RefuseImplicitFloatToInt(llvm::Value* value, llvm::Type* destType, bool destUnsigned) const
{
        if (value == nullptr || destType == nullptr) return;
        if (!value->getType()->isFloatingPointTy() || !destType->isIntegerTy()) return;
        if (destType->isIntegerTy(1)) return;
        const char* srcName = value->getType()->isFloatTy() ? "float"
                            : value->getType()->isDoubleTy() ? "double" : "floating-point";
        LogError(std::format("implicit conversion from '{}' to '{}' loses the fractional part; "
                             "use an explicit cast",
                             srcName, IntegerTypeSpelling(destType->getIntegerBitWidth(), destUnsigned)));
}

// T119: a constant element must fit the destination exactly (no truncation, no sign change), the
// way clang's brace narrowing rule decides. The widened compare keeps 2^bits representable.
void LLVMBackend::RefuseNarrowingBraceConstant(llvm::Value* value, bool srcUnsigned, llvm::Type* destType,
                                               bool destUnsigned) const
{
        if (nativeBraceDepth == 0 || value == nullptr || destType == nullptr) return;
        const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
        if (constant == nullptr || !destType->isIntegerTy() || destType->isIntegerTy(1)
            || constant->getType()->isIntegerTy(1))
            return;
        const unsigned bits = destType->getIntegerBitWidth();
        const unsigned wide = std::max(constant->getBitWidth(), bits) + 2;
        const llvm::APInt value2 = srcUnsigned ? constant->getValue().zext(wide) : constant->getValue().sext(wide);
        const llvm::APInt low = destUnsigned ? llvm::APInt(wide, 0) : llvm::APInt::getSignedMinValue(bits).sext(wide);
        const llvm::APInt high = destUnsigned ? llvm::APInt::getMaxValue(bits).zext(wide)
                                              : llvm::APInt::getSignedMaxValue(bits).sext(wide);
        if (!value2.slt(low) && !value2.sgt(high)) return;
        llvm::SmallString<32> digits;
        value2.toString(digits, 10, true);
        LogError(std::format("integer constant {} cannot be narrowed to type '{}' in a brace-list "
                             "initializer; use an explicit cast",
                             std::string(digits.str()), IntegerTypeSpelling(bits, destUnsigned)));
}

// An out-of-range operand makes fptosi / fptoui poison; frozen, the result is some value of its type.
// Constants stay unfrozen, so the located out-of-range error still sees them.
llvm::Value* LLVMBackend::FreezeFloatToInt(llvm::Value* value, llvm::Value* source)
{
        if (value == nullptr || llvm::isa<llvm::Constant>(source)) return value;
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(source))
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand());
                global != nullptr && global->isConstant() && global->hasInitializer()
                && llvm::isa<llvm::ConstantFP>(global->getInitializer()))
                return value;
        return builder->CreateFreeze(value, "fp.to.int.freeze");
}

llvm::Value* LLVMBackend::CreateCast(llvm::Value* value, llvm::Type* destType, bool isSigned, bool destUnsigned)
{
        auto srcType = value->getType();

        if (srcType == destType)
            return value;

        // A function address converted to a scalar is the forgot-the-parens bug
        // ('double pi = Math.PI;') - reject before it bitcasts into garbage.
        if (destType->isIntegerTy() || destType->isFloatingPointTy())
            RejectBareFunctionValue(value);

        // A cast to bool is a truth test, not a narrowing: '(bool)2' is true. Truncating to i1
        // would keep only bit 0, so route every source shape through the condition coercion.
        if (destType->isIntegerTy(1))
        {
            RegisterTestedOwner(value);
            return CoerceToBoolCondition(value);
        }

        // Integer <-> Integer
        if (srcType->isIntegerTy() && destType->isIntegerTy())
        {
            unsigned srcBits = srcType->getIntegerBitWidth();
            unsigned dstBits = destType->getIntegerBitWidth();
            if (dstBits < srcBits)
                return builder->CreateTrunc(value, destType);
            // i1 (bool) and unsigned types zero-extend; signed types sign-extend
            if (srcBits == 1 || !isSigned)
                return builder->CreateZExt(value, destType);
            return builder->CreateSExt(value, destType);
        }

        // Float <-> Float
        if (srcType->isFloatingPointTy() && destType->isFloatingPointTy())
        {
            if (destType->getScalarSizeInBits() < srcType->getScalarSizeInBits())
                return builder->CreateFPTrunc(value, destType);
            else
                return builder->CreateFPExt(value, destType);
        }

        // Integer -> Float; bool (i1) is unsigned: true -> 1.0, never -1.0.
        if (srcType->isIntegerTy() && destType->isFloatingPointTy())
        {
            if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value))
                return ConvertIntegerConstantToFloatingPoint(constant, destType,
                    !isSigned || srcType->isIntegerTy(1));
            return isSigned && !srcType->isIntegerTy(1) ? builder->CreateSIToFP(value, destType)
                            : builder->CreateUIToFP(value, destType);
        }

        // Float -> Integer
        if (srcType->isFloatingPointTy() && destType->isIntegerTy())
        {
            llvm::Value* converted = destUnsigned
                ? builder->CreateFPToUI(value, destType) : builder->CreateFPToSI(value, destType);
            return FreezeFloatToInt(converted, value);
        }

        // Pointer -> Integer
        if (srcType->isPointerTy() && destType->isIntegerTy())
        {
            // An integer hides provenance from every later check: the flush keeps the temp alive
            // when the integer escapes (see ClaimIntLaunderedPtrTemps).
            llvm::Value* asInt = builder->CreatePtrToInt(value, destType);
            RecordPtrToIntOfTemp(asInt, value);
            return asInt;
        }

        // Integer -> Pointer
        if (srcType->isIntegerTy() && destType->isPointerTy())
        {
            // inttoptr zero-extends a narrow source; widen with the source's sign
            // first so (void*)(-2) yields 0xff...fe (RTLD_DEFAULT-style sentinels).
            unsigned ptrBits = module->getDataLayout().getPointerSizeInBits();
            if (srcType->getIntegerBitWidth() < ptrBits)
                value = CreateCast(value, llvm::Type::getIntNTy(*context, ptrBits), isSigned);
            return builder->CreateIntToPtr(value, destType);
        }

        // Pointer -> Pointer (reinterpret)
        if (srcType->isPointerTy() && destType->isPointerTy())
            return builder->CreateBitCast(value, destType);

        // Struct -> Pointer: invalid; caller should have emitted an error already.
        // Return the value unchanged rather than letting LLVM assert.
        if (srcType->isStructTy() && destType->isPointerTy())
        {
            if (auto* converted = ConvertAggregateViaImplicitConversionOperator(value, destType))
                return converted;
            LogError("cannot assign a struct value to a pointer variable - take the address with '&'");
            return value;
        }

        /*
         * A simd VECTOR is not an aggregate to LLVM - Type::isAggregateType() covers struct and
         * array only - so the two aggregate guards below never see one, and it used to fall all
         * the way through to the fallback bitcast. That bitcast is invalid whenever the sizes
         * differ (<8 x float> is 256 bits, i32 is 32), and when the source is a Constant it folds
         * into an unchecked ConstantExpr instead, which reaches SelectionDAG. Reject it here with
         * a source location. Scalar -> vector is deliberately NOT handled: that is the splat
         * (`simd<float,8> v = 1.0;`), which the declaration path converts before reaching here.
         */
        if (srcType->isVectorTy() && srcType != destType)
        {
            auto laneCount = [](llvm::Type* t) {
                auto* fv = llvm::dyn_cast<llvm::FixedVectorType>(t);
                return fv != nullptr ? (uint64_t)fv->getNumElements() : (uint64_t)0;
            };
            if (destType->isVectorTy())
                LogError(std::format(
                    "cannot convert simd vector storage with {} lanes to simd vector storage with "
                    "{} lanes - a simd vector converts only to the same lane count and element "
                    "type. Rebuild the value at the destination shape instead.",
                    laneCount(srcType), laneCount(destType)));
            else if (destType->isAggregateType())
                LogError(std::format(
                    "cannot store simd vector storage with {} lanes into {} - store the lanes "
                    "individually with 'simd<T,N>.store(array, index)', or read one lane with "
                    "'v[i]'.",
                    laneCount(srcType), DescribeAggregateStorageShape(destType)));
            else
                LogError(std::format(
                    "cannot convert simd vector storage with {} lanes to a single value - read one "
                    "lane with 'v[i]', or reduce the vector with 'simd<T,N>.reduce_add(v)' "
                    "('reduce_min' / 'reduce_max' also reduce to a scalar).",
                    laneCount(srcType)));
            return value;
        }

        /*
         * A bitcast may not have an aggregate operand at all, so a non-aggregate -> aggregate
         * conversion here is a pure backstop: every spelling that reaches it would otherwise fail
         * module verification, or - when the source is a Constant, which folds the cast into an
         * unchecked ConstantExpr - miscompile or crash the compiler in SelectionDAG. The front end
         * rejects the known spellings with a construct-specific message; this catches the ones
         * nobody enumerated, and gives them a source location.
         */
        if (destType->isAggregateType() && !srcType->isAggregateType())
        {
            // A null source zeroes the storage, matching the '= nullptr' carve-out on the pointer
            // path. Rejecting '= 0' while accepting '= nullptr' on the same storage is arbitrary.
            auto* srcConst = llvm::dyn_cast<llvm::Constant>(value);
            if (srcConst != nullptr && srcConst->isNullValue())
                return llvm::Constant::getNullValue(destType);

            // Null macro loads and joins made only from null spellings initialize closure slots.
            if (srcType->isPointerTy() && destType == GetClosureFatPtrType()
                && IsNullFunctionSlotJoin(value))
                return llvm::Constant::getNullValue(destType);
            if (srcType->isPointerTy())
            {
                LogError(std::format(
                    "cannot store a pointer value into {} - a fixed array is not assignable from a "
                    "pointer or a string literal. Assign its elements individually, or declare the "
                    "destination as a pointer 'T*' or an array view 'T[]' to borrow the source "
                    "instead of copying it.",
                    DescribeAggregateStorageShape(destType)));
                return value;
            }
            LogError(std::format(
                "cannot store a single scalar value into {} - a fixed array or struct is not "
                "assignable from one value. Use '= default' to zero it, a brace list to fill it, "
                "or assign its elements or fields individually.",
                DescribeAggregateStorageShape(destType)));
            return value;
        }

        // Aggregate operand: the frontend should have decayed a fixed array to a
        // pointer (or rejected the cast) before reaching here. Emit a diagnostic
        // instead of a bitcast LLVM's verifier would reject.
        if (srcType->isAggregateType())
        {
            // A class value with an IMPLICIT conversion operator reaches its scalar destination
            // here ('int i = k;'): apply the operator, plus at most one standard conversion.
            if (auto* converted = ConvertAggregateViaImplicitConversionOperator(value, destType))
                return converted;
            // A struct source is never an array: name it (demangled) instead of the decay rule.
            // Not a convertibility claim: a converting constructor may still apply upstream.
            if (auto* srcStruct = llvm::dyn_cast<llvm::StructType>(srcType))
            {
                auto spell = [&](llvm::StructType* st) {
                    return st->hasName() ? SpellType(*this, TypeAndValue{ .TypeName = st->getName().str() })
                                         : std::string("<anonymous struct>");
                };
                const std::string srcName = spell(srcStruct);
                if (auto* destStruct = llvm::dyn_cast<llvm::StructType>(destType))
                    LogError(std::format("cannot assign '{}' to '{}': cannot cast an aggregate value - "
                        "cannot initialize or assign '{}' from unrelated struct type '{}'",
                        srcName, spell(destStruct), spell(destStruct), srcName));
                else
                    LogError(std::format("cannot cast an aggregate value - cannot initialize or "
                        "assign a non-struct value from unrelated struct type '{}'", srcName));
                return value;
            }
            LogError("cannot cast an aggregate value - a fixed array decays to a pointer to its first element");
            return value;
        }

        // Fallback: BitCast for same-size reinterpretation
        return builder->CreateBitCast(value, destType);
    }

llvm::Value* LLVMBackend::CreateCast(llvm::Instruction::CastOps op, llvm::Value* value, llvm::Type* destType)
{
        return builder->CreateCast(op, value, destType);
    }

LLVMBackend::NamedVariable LLVMBackend::EmitBitfieldRead(
        llvm::Value* storagePtr,
        llvm::Type* storageTy,
        const BitfieldInfo& bf,
        const std::string& parentVariableName,
        const std::string& owningStructName)
{
        auto* wordTy = GetBitfieldWordType(storageTy);
        auto* word = LoadBitfieldWord(storagePtr, storageTy);
        unsigned w = bf.BitWidth;
        unsigned off = bf.BitOffset;
        unsigned storageBits = (unsigned)word->getType()->getIntegerBitWidth();
        bool isUnsigned = bf.IsUnsigned || bf.TypeName == "bool";
        // Sign-aware extraction. Unsigned: (word >> off) & ((1<<w)-1). Signed: shift the
        // bitfield's MSB up to the word MSB, then arithmetic-shift right to sign-extend.
        llvm::Value* shifted;
        if (isUnsigned)
        {
            auto* shr = builder->CreateLShr(word, llvm::ConstantInt::get(word->getType(), off));
            uint64_t mask = (w == 64) ? ~uint64_t(0) : ((uint64_t(1) << w) - 1);
            shifted = builder->CreateAnd(shr, llvm::ConstantInt::get(word->getType(), mask));
        }
        else
        {
            unsigned leftShift = storageBits - w - off;
            auto* shl = builder->CreateShl(word, llvm::ConstantInt::get(word->getType(), leftShift));
            shifted = builder->CreateAShr(shl, llvm::ConstantInt::get(word->getType(), storageBits - w));
        }

        DeclTypeAndValue bfType{};
        bfType.TypeName = bf.TypeName;
        std::string enumBacking = GetEnumBackingType(bf.TypeName);
        if (!enumBacking.empty() || bfType.Rare.engaged())
            bfType.Rare.mut().EnumBacking = std::move(enumBacking);
        bfType.VariableName = bf.Name;
        bfType.IsBitfield = true;
        bfType.BitWidth = bf.BitWidth;
        bfType.BitOffset = bf.BitOffset;
        bfType.StorageFieldIndex = bf.StorageFieldIndex;
        // Carry the lock-group guardian so the shared guard predicates see a bitfield
        // exactly as they see a plain field on both member doors.
        if (!bf.GuardedBy.empty() || bfType.Rare.engaged())
            bfType.Rare.mut().GuardedBy = bf.GuardedBy;

        NamedVariable nv{};
        nv.Primary = shifted;
        nv.BaseType = shifted->getType();
        nv.Storage = nullptr;  // bitfields have no addressable storage
        nv.TypeAndValue = bfType;
        if (!parentVariableName.empty() || nv.TypeAndValue.Rare.engaged())
            nv.TypeAndValue.Rare.mut().ParentVariableName = parentVariableName;
        nv.OwningStructName = owningStructName;
        nv.FieldName = bf.Name;
        nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::BitfieldStorage, storagePtr);
        nv.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::BitfieldStorageType, storageTy);
        nv.BitfieldOffset = bf.BitOffset;
        nv.BitfieldWidth = bf.BitWidth;
        nv.BitfieldUnsigned = isUnsigned;
        return nv;
    }

llvm::Type* LLVMBackend::GetBitfieldWordType(llvm::Type* storageTy) const
{
        auto* arrayTy = llvm::dyn_cast<llvm::ArrayType>(storageTy);
        if (arrayTy && arrayTy->getElementType()->isIntegerTy(8))
            return llvm::IntegerType::get(*context, static_cast<unsigned>(arrayTy->getNumElements() * 8));
        return storageTy;
    }

llvm::Value* LLVMBackend::LoadBitfieldWord(llvm::Value* storagePtr, llvm::Type* storageTy)
{
        auto* wordTy = GetBitfieldWordType(storageTy);
        auto* wordPtr = builder->CreatePointerCast(storagePtr, llvm::PointerType::get(*context, 0));
        auto* load = builder->CreateLoad(wordTy, wordPtr);
        // Only a byte run ([N x i8], placed by clang at any byte) needs unaligned access.
        if (wordTy != storageTy) load->setAlignment(llvm::Align(1));
        return load;
    }

llvm::Value* LLVMBackend::PromoteBitfieldRead(llvm::Value* value, bool readUnsigned)
{
        return builder->CreateIntCast(value, builder->getInt32Ty(), !readUnsigned);
    }

void LLVMBackend::EmitBitfieldIncrement(llvm::Value* storagePtr, llvm::Type* storageTy, unsigned offset,
                                        unsigned width, bool isBool, int amount)
{
        auto* word = LoadBitfieldWord(storagePtr, storageTy);
        auto* wordTy = word->getType();
        const unsigned bits = wordTy->getIntegerBitWidth();
        const llvm::APInt valueMask = llvm::APInt::getLowBitsSet(bits, width);
        auto* field = builder->CreateAnd(builder->CreateLShr(word, offset), valueMask);
        auto* sum = builder->CreateAdd(field, llvm::ConstantInt::getSigned(wordTy, amount));
        llvm::Value* next = isBool
            ? builder->CreateZExt(builder->CreateICmpNE(sum, llvm::ConstantInt::get(wordTy, 0)), wordTy)
            : builder->CreateAnd(sum, valueMask);
        auto* kept = builder->CreateAnd(word, ~valueMask.shl(offset));
        StoreBitfieldWord(storagePtr, storageTy, builder->CreateOr(kept, builder->CreateShl(next, offset)));
    }

void LLVMBackend::StoreBitfieldWord(llvm::Value* storagePtr, llvm::Type* storageTy, llvm::Value* word)
{
        auto* wordTy = GetBitfieldWordType(storageTy);
        auto* wordPtr = builder->CreatePointerCast(storagePtr, llvm::PointerType::get(*context, 0));
        auto* store = builder->CreateStore(word, wordPtr);
        if (wordTy != storageTy) store->setAlignment(llvm::Align(1));
    }

unsigned LLVMBackend::BitfieldStorageBits(const std::string& typeName)
{
        if (typeName == "bool")  return 8;   // CFlat bool is i8 in storage
        if (typeName == "char" || typeName == "i8"  || typeName == "u8" || typeName == "c8")  return 8;
        if (typeName == "short"|| typeName == "i16" || typeName == "u16" || typeName == "c16") return 16;
        if (typeName == "int"  || typeName == "i32" || typeName == "u32" || typeName == "c32") return 32;
        if (typeName == "i64" || typeName == "u64") return 64;
        if (typeName == "i128" || typeName == "u128") return 128;
        // target-native C `long` / `unsigned long`
        if (typeName == "long" || typeName == "ulong") return longBits_;
        if (typeName == "wchar") return wcharBits_;
        return 0;
    }

std::vector<LLVMBackend::DeclTypeAndValue> LLVMBackend::PackBitfields(
        const std::vector<DeclTypeAndValue>& in,
        std::vector<BitfieldInfo>& outBitfields,
        bool itaniumPacking,
        bool unionPacking,
        bool alignAwareCRecordPacking,
        bool packedCRecord)
{
        std::vector<DeclTypeAndValue> out;
        outBitfields.clear();
        int synthIdx = 0;
        uint64_t naturalEnd = 0;
        bool naturalEndKnown = true;
        const auto& dataLayout = module->getDataLayout();
        auto appendNaturalField = [&](const DeclTypeAndValue& field) {
            if (!alignAwareCRecordPacking || !naturalEndKnown) return;
            llvm::Type* fieldType = GetType(field);
            if (fieldType == nullptr || !fieldType->isSized())
            {
                naturalEndKnown = false;
                return;
            }
            const uint64_t alignment = packedCRecord ? 1 : GetFieldSlotAlignment(field, fieldType);
            naturalEnd = llvm::alignTo(naturalEnd, alignment)
                + static_cast<uint64_t>(dataLayout.getTypeAllocSize(fieldType));
        };
        if (unionPacking)
        {
            for (const auto& field : in)
            {
                if (!field.IsBitfield)
                {
                    out.push_back(field);
                    continue;
                }
                const std::string& storageType = field.IntegralSpelling();
                const unsigned storageBits = BitfieldStorageBits(storageType);
                if (storageBits == 0)
                {
                    LogError("bitfield '" + field.VariableName + "' has unsupported underlying type '"
                             + SpellType(*this, field) + "' (must be an integer or bool type)");
                    continue;
                }
                if (field.BitWidth > storageBits)
                {
                    LogError("bitfield '" + field.VariableName + "' width " + std::to_string(field.BitWidth)
                           + " exceeds underlying type '" + SpellType(*this, field) + "' width "
                           + std::to_string(storageBits));
                    continue;
                }
                if (field.BitWidth == 0) continue;

                DeclTypeAndValue storage = field;
                storage.TypeName = storageType;
                if (storage.Rare.engaged()) storage.Rare.mut().EnumBacking.clear();
                storage.VariableName = "__bf" + std::to_string(synthIdx++);
                storage.IsBitfield = false;
                storage.IsBitfieldStorage = true;
                storage.BitWidth = 0;
                storage.BitOffset = 0;
                storage.StorageFieldIndex = 0;
                storage.Initializer = nullptr;
                storage.BraceInitializer = nullptr;
                storage.Annotations.clear();
                if (storage.Rare.engaged()) storage.Rare.mut().GuardedBy.clear();
                const unsigned index = static_cast<unsigned>(out.size());
                out.push_back(std::move(storage));

                if (!field.VariableName.empty())
                {
                    BitfieldInfo info;
                    info.Name = field.VariableName;
                    info.TypeName = field.TypeName;
                    info.IsUnsigned = field.IsUnsignedInteger() != -1 || field.TypeName == "bool";
                    info.StorageFieldIndex = index;
                    info.BitOffset = 0;
                    info.BitWidth = field.BitWidth;
                    info.GuardedBy = field.Rare.get().GuardedBy;
                    info.Annotations = field.Annotations;
                    outBitfields.push_back(std::move(info));
                }
                if (field.Initializer != nullptr && !field.VariableName.empty())
                    out[index].BitfieldDefaults.push_back(BitfieldDefault{ field.VariableName,
                        field.TypeName, 0, field.BitWidth,
                        field.IsUnsignedInteger() != -1 || field.TypeName == "bool", field.Initializer });
            }
            return out;
        }
        size_t i = 0;
        while (i < in.size())
        {
            const auto& cur = in[i];
            if (!cur.IsBitfield)
            {
                out.push_back(cur);
                appendNaturalField(out.back());
                i++;
                continue;
            }

            unsigned storageBits = BitfieldStorageBits(cur.IntegralSpelling());
            if (storageBits == 0)
            {
                LogError("bitfield '" + cur.VariableName + "' has unsupported underlying type '"
                         + SpellType(*this, cur) + "' (must be an integer or bool type)");
                i++;
                continue;
            }
            if (cur.BitWidth > storageBits)
            {
                LogError("bitfield '" + cur.VariableName + "' width " + std::to_string(cur.BitWidth)
                       + " exceeds underlying type '" + SpellType(*this, cur) + "' width " + std::to_string(storageBits));
                i++;
                continue;
            }

            // Width-0 acts as a boundary marker; close any open run (here means
            // do not start one). A name is permitted but inaccessible (it has
            // zero bits) - mirrors MSVC's lenient interpretation rather than the
            // strict C standard which only allows the unnamed form.
            if (cur.BitWidth == 0)
            {
                i++;
                continue;
            }

            // Open a new storage unit using the underlying type of the first bitfield.
            unsigned storageIdx = (unsigned)out.size();
            unsigned bitOffset = 0;
            unsigned currentStorageBits = storageBits;
            DeclTypeAndValue storage = cur;
            storage.TypeName = cur.IntegralSpelling();
            if (storage.Rare.engaged()) storage.Rare.mut().EnumBacking.clear();
            // C++ bool bitfields share a byte-sized allocation unit. Keep the semantic
            // bitfield type as bool in BitfieldInfo, but make the synthetic ABI slot a byte so
            // by-value aggregate coercion preserves flags above bit 0.
            if (storage.TypeName == "bool")
                storage.TypeName = "u8";
            uint64_t storageOffset = 0;
            bool storageOffsetKnown = false;
            if (alignAwareCRecordPacking && naturalEndKnown)
            {
                llvm::Type* storageType = GetType(storage);
                if (storageType != nullptr && storageType->isSized())
                {
                    const uint64_t alignment = packedCRecord ? 1 : GetFieldSlotAlignment(storage, storageType);
                    storageOffset = naturalEnd - (naturalEnd % alignment);
                    bitOffset = static_cast<unsigned>((naturalEnd - storageOffset) * 8);
                    if (bitOffset + cur.BitWidth > currentStorageBits)
                    {
                        storageOffset = llvm::alignTo(naturalEnd, alignment);
                        bitOffset = 0;
                    }
                    storageOffsetKnown = true;
                }
            }
            storage.VariableName = "__bf" + std::to_string(synthIdx++);
            storage.IsBitfield = false;     // the storage slot itself isn't a bitfield
            storage.IsBitfieldStorage = true;
            storage.BitWidth = 0;
            storage.BitOffset = 0;
            storage.StorageFieldIndex = 0;
            storage.Initializer = nullptr;  // zeroed by default; per-bitfield init handled at field-init time
            storage.BraceInitializer = nullptr;
            storage.Annotations.clear();
            if (storage.Rare.engaged()) storage.Rare.mut().GuardedBy.clear();
            out.push_back(storage);

            // Greedily attach bitfields that fit. Itanium ignores declared type changes,
            // and its allocation unit grows to the widest participating base type. MSVC
            // closes the unit only when the declared type SIZE changes (int/unsigned share).
            while (i < in.size() && in[i].IsBitfield
                   && (itaniumPacking || BitfieldStorageBits(in[i].IntegralSpelling()) == storageBits))
            {
                const auto& bf = in[i];
                if (bf.BitWidth == 0)
                {
                    // Width-0 marker closes the current unit; consume and stop.
                    i++;
                    break;
                }
                const unsigned bfStorageBits = BitfieldStorageBits(bf.IntegralSpelling());
                if (bfStorageBits == 0)
                {
                    LogError("bitfield '" + bf.VariableName + "' has unsupported underlying type '"
                             + SpellType(*this, bf) + "' (must be an integer or bool type)");
                    i++;
                    continue;
                }
                if (bf.BitWidth > bfStorageBits)
                {
                    LogError("bitfield '" + bf.VariableName + "' width " + std::to_string(bf.BitWidth)
                           + " exceeds underlying type '" + SpellType(*this, bf) + "' width " + std::to_string(bfStorageBits));
                    i++;
                    continue;
                }
                const unsigned candidateStorageBits = itaniumPacking
                    ? std::max(currentStorageBits, bfStorageBits)
                    : currentStorageBits;
                if (bitOffset + bf.BitWidth > candidateStorageBits)
                {
                    // Doesn't fit - leave it for the outer loop to start a new unit.
                    break;
                }
                if (alignAwareCRecordPacking && bfStorageBits > currentStorageBits)
                {
                    llvm::Type* bfType = GetType(bf);
                    if (bfType == nullptr || !bfType->isSized() || !storageOffsetKnown)
                        break;
                    const uint64_t alignment = packedCRecord ? 1 : GetFieldSlotAlignment(bf, bfType);
                    if (storageOffset % alignment != 0) break;
                }
                if (itaniumPacking && bfStorageBits > currentStorageBits)
                {
                    currentStorageBits = bfStorageBits;
                    storage.TypeName = bf.TypeName == "bool" ? "u8" : bf.IntegralSpelling();
                    if (storage.Rare.engaged()) storage.Rare.mut().EnumBacking.clear();
                    out[storageIdx].TypeName = storage.TypeName;
                }
                if (!bf.VariableName.empty())
                {
                    BitfieldInfo info;
                    info.Name = bf.VariableName;
                    info.TypeName = bf.TypeName;
                    info.IsUnsigned = (bf.IsUnsignedInteger() != -1) || bf.TypeName == "bool";
                    info.StorageFieldIndex = storageIdx;
                    info.BitOffset = bitOffset;
                    info.BitWidth = bf.BitWidth;
                    info.GuardedBy = bf.Rare.get().GuardedBy;
                    info.Annotations = bf.Annotations;
                    outBitfields.push_back(info);
                }
                if (bf.Initializer != nullptr && !bf.VariableName.empty())
                    out[storageIdx].BitfieldDefaults.push_back(BitfieldDefault{ bf.VariableName,
                        bf.TypeName, bitOffset, bf.BitWidth,
                        bf.IsUnsignedInteger() != -1 || bf.TypeName == "bool", bf.Initializer });
                // Anonymous (no name) bitfield reserves bits but is unreachable.
                bitOffset += bf.BitWidth;
                i++;
            }
            if (alignAwareCRecordPacking)
            {
                llvm::Type* storageType = GetType(out[storageIdx]);
                if (storageOffsetKnown && storageType != nullptr && storageType->isSized())
                    naturalEnd = storageOffset + static_cast<uint64_t>(dataLayout.getTypeAllocSize(storageType));
                else
                    naturalEndKnown = false;
            }
            // Outer-loop continue: next iteration handles whatever didn't fit.
        }
        return out;
    }

uint64_t LLVMBackend::GetFieldSlotAlignment(const DeclTypeAndValue& f, llvm::Type* t) const
{
        uint64_t a = 1;
        if (t && t->isSized())
            a = module->getDataLayout().getABITypeAlign(t).value();
        if (f.UserAlignValue > a) a = f.UserAlignValue;
        if (!f.Pointer && !f.ElemPointer && !f.IsInterface && !f.IsInterfacePointer
            && !f.IsFunctionPointer && !f.IsArrayView)
        {
            auto it = dataStructures.find(f.TypeName);
            if (it != dataStructures.end() && it->second.UserRequestedAlignment > a)
                a = it->second.UserRequestedAlignment;
        }
        return a;
    }

bool LLVMBackend::FieldsNeedAlignmentPadding(const std::vector<DeclTypeAndValue>& in) const
{
        for (const auto& f : in)
        {
            if (f.UserAlignValue > 1) return true;
            if (f.Pointer || f.ElemPointer || f.IsInterface || f.IsInterfacePointer
                || f.IsFunctionPointer || f.IsArrayView)
                continue;
            auto it = dataStructures.find(f.TypeName);
            if (it != dataStructures.end() && it->second.UserRequestedAlignment > 1)
                return true;
        }
        return false;
    }

std::vector<LLVMBackend::DeclTypeAndValue> LLVMBackend::PadFieldsForAlignment(
        const std::vector<DeclTypeAndValue>& in,
        uint64_t& outMaxAlign,
        std::vector<BitfieldInfo>* bitfields,
        uint64_t declaredAlign)
{
        outMaxAlign = 0;
        if (in.empty() || (declaredAlign <= 1 && !FieldsNeedAlignmentPadding(in)))
            return in;

        const llvm::DataLayout& dl = module->getDataLayout();
        std::vector<DeclTypeAndValue> out;
        out.reserve(in.size() * 2);
        std::vector<unsigned> oldToNew(in.size(), 0);
        // Position: exact (mod == 0, off is the offset) while every field so far is sized. An opaque
        // by-value member (defined later in the file) has no size yet, but its size is a multiple of
        // its alignment, so the offset is then known only modulo mod (off == offset % mod).
        uint64_t off = 0;
        uint64_t mod = 0;
        auto residue = [&](uint64_t m) -> std::optional<uint64_t> {
            if (mod == 0 || m <= mod) return off % m;
            return std::nullopt;
        };
        int padIdx = 0;
        auto addPad = [&](uint64_t bytes) {
            // [N x i8] has alignment 1, so it lands exactly at the current offset.
            DeclTypeAndValue pad;
            pad.TypeName       = "u8";
            pad.VariableName   = "__pad" + std::to_string(padIdx++);
            pad.ConstArraySize = bytes;
            pad.IsPadding      = true;
            out.push_back(pad);
            off = mod == 0 ? off + bytes : (off + bytes) % mod;
        };
        bool sawScannedOpaque = false;
        for (size_t i = 0; i < in.size(); i++)
        {
            llvm::Type* t = GetType(in[i]);
            bool sized = t != nullptr && t->isSized();
            uint64_t size = sized ? dl.getTypeAllocSize(t).getFixedValue() : 0;
            uint64_t abi = sized ? dl.getABITypeAlign(t).value() : 1;
            if (!sized)
            {
                // An opaque member (defined later) whose layout the scan recorded: size and alignment are exact.
                std::vector<std::string> inProgress;
                if (auto known = ScannedFieldLayout(in[i], inProgress))
                {
                    sized = true;
                    size = known->Size;
                    abi = known->Natural;
                    sawScannedOpaque = true;
                    if (known->Align > outMaxAlign) outMaxAlign = known->Align;
                }
            }
            const uint64_t want = GetFieldSlotAlignment(in[i], t);
            if (want > outMaxAlign) outMaxAlign = want;

            // Explicit padding is needed only when the slot is over-aligned past its natural
            // alignment; LLVM places everything else itself.
            bool padded = false;
            if (want > abi)
            {
                auto rw = residue(want);
                auto ra = residue(abi);
                // The bytes to the next `want` boundary cannot be known: report, leave the struct as is.
                if (!rw || !ra) { outMaxAlign = 0; return in; }
                const uint64_t toAlign = (want - *rw) % want;
                const uint64_t naturalGap = (abi - *ra) % abi;
                if (toAlign > naturalGap)
                {
                    addPad(toAlign);
                    padded = true;
                }
            }
            if (!padded)
            {
                // LLVM aligns the field to its ABI alignment itself.
                if (auto ra = residue(abi))
                {
                    const uint64_t gap = (abi - *ra) % abi;
                    off = mod == 0 ? off + gap : (off + gap) % mod;
                }
                else
                {
                    off = 0;   // abi > mod: the aligned start is a multiple of mod
                }
            }
            oldToNew[i] = (unsigned)out.size();
            out.push_back(in[i]);
            if (sized)
            {
                off = mod == 0 ? off + size : (off + size) % mod;
            }
            else
            {
                // Its start is a multiple of want, and its size a multiple of its real alignment (>= want).
                mod = want > 1 ? want : 1;
                off = 0;
            }
        }

        // Inexact tail: the struct size must reach its alignment, which only the residue can tell.
        // The owner's own alignas (declaredAlign) is honoured here too: CreateStructType skips its
        // natural tail when a member is opaque.
        const uint64_t tailAlign = std::max(outMaxAlign, declaredAlign);
        if ((mod != 0 || sawScannedOpaque) && tailAlign > 1)
        {
            auto rt = residue(tailAlign);
            if (!rt) { outMaxAlign = 0; return in; }
            if (const uint64_t tail = (tailAlign - *rt) % tailAlign; tail != 0) addPad(tail);
        }

        if (bitfields != nullptr)
            for (auto& bf : *bitfields)
                if (bf.StorageFieldIndex < oldToNew.size())
                    bf.StorageFieldIndex = oldToNew[bf.StorageFieldIndex];

        return out;
    }

std::optional<LLVMBackend::ScannedLayout> LLVMBackend::ScannedFieldLayout(
        const DeclTypeAndValue& field, std::vector<std::string>& inProgress)
{
        const llvm::DataLayout& dl = module->getDataLayout();
        llvm::Type* t = GetType(field);
        if (t != nullptr && t->isSized())
        {
            const uint64_t natural = dl.getABITypeAlign(t).value();
            return ScannedLayout{ dl.getTypeAllocSize(t).getFixedValue(), natural, natural };
        }
        if (field.Pointer || field.ElemPointer || field.IsInterface || field.IsInterfacePointer
            || field.IsFunctionPointer || field.IsArrayView)
            return std::nullopt;
        auto aggregate = ScannedAggregateLayout(field.TypeName, inProgress);
        if (!aggregate) return std::nullopt;
        // GetType gave [N x opaque] for an array, so the count is still on the field.
        const uint64_t count = field.ConstArraySize > 0 ? field.ConstArraySize : 1;
        return ScannedLayout{ aggregate->Size * count, aggregate->Align, aggregate->Natural };
}

// Layout of a plain aggregate from its recorded members, mirroring PadFieldsForAlignment: each field
// sits at a multiple of its slot alignment (its own alignas or its aggregate's), else its natural one.
std::optional<LLVMBackend::ScannedLayout> LLVMBackend::ScannedAggregateLayout(
        const std::string& name, std::vector<std::string>& inProgress)
{
        auto it = scannedAggregates_.find(name);
        if (it == scannedAggregates_.end() || !it->second.Plain) return std::nullopt;
        if (std::find(inProgress.begin(), inProgress.end(), name) != inProgress.end()) return std::nullopt;
        const ScannedAggregate aggregate = it->second;
        inProgress.push_back(name);
        uint64_t off = 0;
        uint64_t align = std::max<uint64_t>(1, aggregate.DeclaredAlign);
        uint64_t natural = 1;
        bool ok = true;
        for (const auto& member : aggregate.Members)
        {
                auto fieldLayout = ScannedFieldLayout(member, inProgress);
                if (!fieldLayout) { ok = false; break; }
                const uint64_t place = std::max(fieldLayout->Natural, GetFieldSlotAlignment(member, GetType(member)));
                off = llvm::alignTo(off, place) + fieldLayout->Size;
                align = std::max(align, std::max(place, fieldLayout->Align));
                natural = std::max(natural, fieldLayout->Natural);
        }
        inProgress.pop_back();
        if (!ok) return std::nullopt;
        return ScannedLayout{ llvm::alignTo(off, align), align, natural };
}

std::vector<LLVMBackend::TypeAndValue> LLVMBackend::FunctionReturnTypes(const std::string& name) const
{
    std::vector<TypeAndValue> result;
    if (auto found = functionTable.find(name); found != functionTable.end())
        for (const auto& symbol : found->second)
            if (!symbol.IsMethod) result.push_back(symbol.ReturnType);
    return result;
}

std::vector<LLVMBackend::TypeAndValue> LLVMBackend::SingleParameterConstructors(const std::string& typeName) const
{
    std::vector<TypeAndValue> result;
    if (auto found = functionTable.find(typeName); found != functionTable.end())
        for (const auto& symbol : found->second)
            if (!symbol.IsCxx && !symbol.IsMethod && symbol.Parameters.size() == 1) result.push_back(symbol.Parameters[0]);
    return result;
}

std::optional<uint8_t> LLVMBackend::DeclaredStaticTraits(const std::string& name)
{
        const auto data = dataStructures.find(name);
        if (data == dataStructures.end() || data->second.StructType == nullptr || data->second.StructType->isOpaque())
            return std::nullopt;
        if (data->second.StaticTraits != 0) return data->second.StaticTraits;
        // A record with no CFlat definition (C, C++, WinRT).
        return static_cast<uint8_t>(TraitUnproven | (IsOwningValueType(name) ? TraitOwning : 0));
}

antlr4::ParserRuleContext* LLVMBackend::MaterializeGenericAggregate(const std::string& name)
{
        if (gts.genericStructTemplates.count(name) != 0) return MaterializeGenericStruct(name);
        if (gts.genericClassTemplates.count(name) != 0) return MaterializeGenericClass(name);
        return nullptr;
}

bool LLVMBackend::UniqueChainReaches(const std::string& from, const std::string& target,
                                     const std::string& currentName,
                                     const std::vector<DeclTypeAndValue>* currentFields) const
{
        std::unordered_set<std::string> seen;
        std::vector<std::string> pending{ from };
        while (!pending.empty())
        {
            std::string t = std::move(pending.back());
            pending.pop_back();
            if (t == target) return true;
            if (!seen.insert(t).second) continue;
            const std::vector<DeclTypeAndValue>* fields = nullptr;
            if (t == currentName && currentFields != nullptr)
                fields = currentFields;
            else
            {
                auto it = dataStructures.find(t);
                if (it == dataStructures.end()) continue;
                fields = &it->second.StructFields;
            }
            for (const auto& f : *fields)
            {
                bool coreUnique = !f.Pointer
                    && (IsCoreUniqueType(f.TypeName)
                        || MangledBase(f.TypeName) == "unique");
                if ((f.IsUnique
                        && f.Pointer && !f.ElemPointer) || coreUnique)
                    pending.push_back(coreUnique ? MangledGenericArgument(*this, f.TypeName)
                                                 : f.TypeName);
            }
        }
        return false;
    }

bool LLVMBackend::HasUniqueDestructionCycle(const std::string& name,
                                             const std::vector<LLVMBackend::DeclTypeAndValue>& fields,
                                             std::string* fieldName) const
{
        for (const auto& f : fields)
        {
            bool coreUnique = !f.Pointer
                && (IsCoreUniqueType(f.TypeName)
                    || MangledBase(f.TypeName) == "unique");
            if ((!f.IsUnique
                    || !f.Pointer || f.ElemPointer) && !coreUnique) continue;
            std::string pointee = coreUnique ? MangledGenericArgument(*this, f.TypeName)
                                             : f.TypeName;
            if (!UniqueChainReaches(pointee, name, name, &fields)) continue;
            if (fieldName != nullptr) *fieldName = f.VariableName;
            return true;
        }
        return false;
    }

void LLVMBackend::RejectUniqueDestructionCycles(const std::string& name, const std::vector<LLVMBackend::DeclTypeAndValue>& fields)
{
        std::string fieldName;
        if (!HasUniqueDestructionCycle(name, fields, &fieldName)) return;
        const std::string displayName = SpellType(*this, TypeAndValue{ .TypeName = name });
        LogError("'unique' on field '" + displayName + "." + fieldName + "' forms a destruction cycle back to '"
                 + displayName + "': the synthesized destructor would recurse without bound. Drop 'unique' and write a destructor with an iterative teardown.");
    }

void LLVMBackend::RejectByValueContainmentCycles(const std::string& name,
                                                  const std::vector<LLVMBackend::DeclTypeAndValue>& fields)
{
        std::unordered_set<std::string> seen;
        std::vector<std::string> path{ name };

        auto fieldsFor = [&](const std::string& typeName) -> const std::vector<DeclTypeAndValue>* {
            if (typeName == name) return &fields;
            auto it = dataStructures.find(typeName);
            if (it == dataStructures.end() || it->second.StructFields.empty()
                || it->second.IsUnion)
                return nullptr;
            return &it->second.StructFields;
        };

        std::function<void(const std::string&)> visit = [&](const std::string& typeName) {
            if (!seen.insert(typeName).second) return;
            const auto* nestedFields = fieldsFor(typeName);
            if (nestedFields == nullptr) return;
            for (const auto& field : *nestedFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsInterface
                    || field.IsInterfacePointer || field.IsArrayView)
                    continue;
                const std::string target = ResolveTypeAlias(field.TypeName);
                if (target.empty() || target == "void" || fieldsFor(target) == nullptr)
                    continue;
                path.push_back(target);
                if (target == name)
                {
                    std::string cycle;
                    for (size_t i = 0; i < path.size(); i++)
                    {
                        if (i > 0) cycle += " -> ";
                        cycle += SpellType(*this, TypeAndValue{ .TypeName = path[i] });
                    }
                    TypeAndValue displayType;
                    displayType.TypeName = typeName;
                    TypeAndValue displayTarget;
                    displayTarget.TypeName = target;
                    LogError("field '" + SpellType(*this, displayType) + "." + field.VariableName
                             + "' contains a by-value cycle (" + cycle
                             + "); recursive value types have no finite size. Make it a pointer ('"
                             + SpellType(*this, displayTarget) + "*') or break the cycle.");
                }
                visit(target);
                path.pop_back();
            }
        };

        visit(name);
    }

llvm::StructType* LLVMBackend::CreateStructType(const std::string& name,
        const std::vector<LLVMBackend::DeclTypeAndValue>& typeAndValues, uint64_t userAlign,
        std::vector<BitfieldInfo>* bitfields, bool isPacked, uint64_t physicalAlignment)
{

        if (typeAndValues.size() > 0)
        {
            // Check before asking LLVM for the core unique<T> value layout. A rejected cycle must
            // not instantiate an unsized recursive wrapper, or expect_error recovery would leave
            // an invalid module behind before it can finish the file.
            RejectUniqueDestructionCycles(name, typeAndValues);
            RejectByValueContainmentCycles(name, typeAndValues);
            std::vector<llvm::Type*> types;

            for (const auto& typeValue : typeAndValues)
            {
                // A FIELD reaches a vtable read through 'h.f is X' without ever passing
                // CreateLocalVariable. Recorded, not rejected: this loop runs during
                // monomorphization, BEFORE the drain that instantiates this very interface.
                if (!typeValue.Pointer)
                    RecordInterfaceMaterialization(typeValue.TypeName, "the type of a struct field");
                // A by-value field of an abstract C++ class is no complete object (clang refuses it).
                if (!typeValue.Pointer && !typeValue.IsAlias && !typeValue.IsInterface
                    && !typeValue.IsArrayView && !IsCxxRecord(name))
                    RejectAbstractCxxClass(typeValue.TypeName, "declare a field of");
                if (!typeValue.Pointer) RequestDeferredCxxPointerPointee(typeValue.TypeName);  // layout consumer
                auto* fieldType = GetType(typeValue);
                std::string genericBase = std::string(MangledBase(typeValue.TypeName));
                bool genericShell = genericBase != "unique"
                    && gts.coreGenericTemplates.count(genericBase) == 0
                    && IsGenericTemplateKey(genericBase);
                // A field (or fixed-array field) of a refused C++ class names the class's reason.
                // An instance with no user origin (a tuple) is left to its declaring site.
                if (!typeValue.Pointer && (gts.activeInstantiationOrigin.valid || MangledBase(name) == name)
                    && RejectUnsizedCxxLayout(fieldType))
                    fieldType = builder->getInt8Ty();
                else if (!typeValue.Pointer && fieldType != nullptr && fieldType->isStructTy()
                    && !fieldType->isSized() && genericShell && !gts.activeInstantiationOrigin.valid)
                {
                    LogError(std::format(
                        "type '{}' is incomplete here (its layout is not available at this point); "
                        "it can only be used through a pointer", SpellType(*this, typeValue)));
                    fieldType = builder->getInt8Ty();
                }
                types.emplace_back(fieldType);
            }

            // alignas(N) on the struct: append a trailing [padBytes x i8] member
            // so getTypeAllocSize matches the padded sizeof. Without this, arrays
            // of the struct stride at the natural size and elements lose alignment.
            // The padding is NOT added to StructFields metadata - user code never
            // sees the synthetic trailing field. Computed BEFORE any setBody call
            // so we only set the body once (LLVM asserts on resetting non-opaque
            // structs).
            // An opaque by-value member has no size yet: PadFieldsForAlignment already sized the tail
            // from its alignment, and the natural size cannot be computed here.
            const bool allMembersSized = std::all_of(types.begin(), types.end(),
                [](llvm::Type* ty) { return ty->isSized(); });
            if (userAlign > 1 && allMembersSized)
            {
                auto* tmp = llvm::StructType::get(*context, types, isPacked);
                uint64_t natural = module->getDataLayout().getTypeAllocSize(tmp);
                uint64_t padded = (natural + userAlign - 1) / userAlign * userAlign;
                if (padded > natural)
                    types.push_back(llvm::ArrayType::get(builder->getInt8Ty(), padded - natural));
            }
            if (physicalAlignment > 1)
            {
                llvm::IntegerType* alignTy = physicalAlignment >= 16 ? builder->getInt128Ty()
                    : physicalAlignment >= 8 ? builder->getInt64Ty()
                    : physicalAlignment >= 4 ? builder->getInt32Ty()
                    : physicalAlignment >= 2 ? builder->getInt16Ty()
                    : builder->getInt8Ty();
                types.push_back(llvm::ArrayType::get(alignTy, 0));
            }

            auto mystuct = dataStructures.find(name);
            if (mystuct == dataStructures.end())
            {
                llvm::StructType* myStruct = llvm::StructType::create(types, name, isPacked);
                dataStructures[name].StructType = myStruct;
                dataStructures[name].StructFields = typeAndValues;
                // Classified lazily by NeedsCxxLoweringType once the field graph is complete.
                dataStructures[name].NeedsCxxLowering = false;
                dataStructures[name].NeedsCxxLoweringKnown = false;
                if (bitfields && !bitfields->empty())
                    dataStructures[name].Bitfields = *bitfields;
                dataStructures[name].typeDescriptor = new llvm::GlobalVariable(
                    *module, builder->getInt8Ty(), true,
                    llvm::GlobalValue::InternalLinkage,
                    builder->getInt8(0), name + "_typedesc");

                if (userAlign > 1)
                    dataStructures[name].UserRequestedAlignment = userAlign;

                RejectUniqueDestructionCycles(name, typeAndValues);
                NoteStructBodySet(myStruct);
                FlushPendingFunctionDeclarations();
                return myStruct;
            }

            // existing struct;
            auto& structData = mystuct->second;
            structData.StructFields = typeAndValues;
            structData.NeedsCxxLowering = false;
            structData.NeedsCxxLoweringKnown = false;
            if (bitfields && !bitfields->empty())
                structData.Bitfields = *bitfields;
            if (structData.StructType->isOpaque())
                structData.StructType->setBody(types, isPacked);
            if (userAlign > 1)
                structData.UserRequestedAlignment = userAlign;

            RejectUniqueDestructionCycles(name, typeAndValues);
            NoteStructBodySet(structData.StructType);
            FlushPendingFunctionDeclarations();
            return structData.StructType;
        }
        else
        {
            auto existing = dataStructures.find(name);
            if (existing != dataStructures.end())
                return existing->second.StructType;

            llvm::StructType* opaqueStruct = llvm::StructType::create(*context, name);
            dataStructures[name].StructType = opaqueStruct;
            dataStructures[name].typeDescriptor = new llvm::GlobalVariable(
                *module, builder->getInt8Ty(), true,
                llvm::GlobalValue::InternalLinkage,
                builder->getInt8(0), name + "_typedesc");
            return opaqueStruct;
        }
    }

llvm::StructType* LLVMBackend::CreateUnionType(const std::string& name,
        const std::vector<DeclTypeAndValue>& typeAndValues, uint64_t userAlign,
        std::vector<BitfieldInfo>* bitfields, bool capAlignToUserAlign)
{
        uint64_t maxSize = 1;
        llvm::Align maxAlign(1);
        llvm::Type* maxAlignMemberTy = nullptr;
        for (const auto& tv : typeAndValues)
        {
            auto* t = GetType(tv);
            // An unsized member (opaque shell / incomplete type) has no layout; sizing it
            // would assert. Callers (RegisterCRecords) abandon such records before reaching
            // here, but guard defensively so this never crashes the compiler.
            if (!t || !t->isSized()) continue;
            uint64_t sz = module->getDataLayout().getTypeAllocSize(t);
            llvm::Align al = module->getDataLayout().getABITypeAlign(t);
            if (sz > maxSize) maxSize = sz;
            if (al > maxAlign) { maxAlign = al; maxAlignMemberTy = t; }
            if (tv.UserAlignValue > userAlign) userAlign = tv.UserAlignValue;
        }
        if (userAlign > 1)
            maxSize = (maxSize + userAlign - 1) / userAlign * userAlign;
        // Imported C union whose clang alignment is below its members' natural alignment.
        if (capAlignToUserAlign && userAlign >= 1 && maxAlign.value() > userAlign)
            maxAlign = llvm::Align(userAlign);

        // Pick an integer element type that satisfies maxAlign so the LLVM struct
        // inherits the correct ABI alignment (LLVM sets struct align = max(element aligns)).
        llvm::Type* bodyTy = nullptr;
        const auto& dl = module->getDataLayout();
        if (maxAlign.value() > 8)
        {
            // Over-8 alignment (i128, simd, cap-lowered C unions): an element whose ABI
            // alignment is exactly maxAlign, then tail padding up to the rounded size.
            llvm::Type* alignElem = llvm::IntegerType::get(*context, maxAlign.value() * 8);
            if (dl.getABITypeAlign(alignElem) != maxAlign)
                alignElem = maxAlignMemberTy;
            if (alignElem != nullptr && dl.getABITypeAlign(alignElem) == maxAlign)
            {
                uint64_t total = (maxSize + maxAlign.value() - 1) / maxAlign.value() * maxAlign.value();
                uint64_t tail = total - dl.getTypeAllocSize(alignElem);
                std::vector<llvm::Type*> elems{alignElem};
                if (tail > 0)
                    elems.push_back(llvm::ArrayType::get(builder->getInt8Ty(), tail));
                bodyTy = llvm::StructType::get(*context, elems);
            }
        }
        if (bodyTy == nullptr)
        {
            llvm::Type* alignTy;
            switch (maxAlign.value())
            {
                case 8:  alignTy = builder->getInt64Ty(); break;
                case 4:  alignTy = builder->getInt32Ty(); break;
                case 2:  alignTy = builder->getInt16Ty(); break;
                default: alignTy = builder->getInt8Ty();  break;
            }
            uint64_t elemSize = dl.getTypeAllocSize(alignTy);
            uint64_t numElems = (maxSize + elemSize - 1) / elemSize;
            bodyTy = llvm::ArrayType::get(alignTy, numElems);
        }

        auto it = dataStructures.find(name);
        llvm::StructType* unionTy;
        if (it != dataStructures.end() && it->second.StructType != nullptr)
        {
            unionTy = it->second.StructType;
            if (unionTy->isOpaque())
                unionTy->setBody(bodyTy);
        }
        else
        {
            unionTy = llvm::StructType::create(*context, {bodyTy}, name);
        }

        auto& sd = dataStructures[name];
        sd.StructType = unionTy;
        sd.StructFields = typeAndValues;
        sd.IsUnion = true;
        if (bitfields != nullptr)
            sd.Bitfields = *bitfields;
        if (userAlign > 1)
            sd.UserRequestedAlignment = userAlign;
        if (sd.typeDescriptor == nullptr)
        {
            sd.typeDescriptor = new llvm::GlobalVariable(
                *module, builder->getInt8Ty(), true,
                llvm::GlobalValue::InternalLinkage,
                builder->getInt8(0), name + "_typedesc");
        }
        FlushPendingFunctionDeclarations();
        return unionTy;
    }

llvm::Value* LLVMBackend::CreateConstant(ConstantVariant constantVariant)
{
        llvm::Value* value = nullptr;

        if (auto* v = std::get_if<bool>(&constantVariant))
        {
            if (*v) { value = builder->getTrue(); }
            else { value = builder->getFalse(); }
        }
        else if (auto* v = std::get_if<char>(&constantVariant))
        {
            value = builder->getInt8(*v);
        }
        else if (auto* v = std::get_if<unsigned char>(&constantVariant))
        {
            value = builder->getInt8(*v);
        }
        else if (auto* v = std::get_if<short>(&constantVariant))
        {
            value = builder->getInt16(*v);
        }
        else if (auto* v = std::get_if<unsigned short>(&constantVariant))
        {
            value = builder->getInt16(*v);
        }
        else if (auto* v = std::get_if<int>(&constantVariant))
        {
            value = builder->getInt32(*v);
        }
        else if (auto* v = std::get_if<unsigned int>(&constantVariant))
        {
            value = builder->getInt32(*v);
        }
        else if (auto* v = std::get_if<int64_t>(&constantVariant))
        {
            value = builder->getInt64(*v);
        }
        else if (auto* v = std::get_if<uint64_t>(&constantVariant))
        {
            value = builder->getInt64(*v);
        }
        else if (auto* v = std::get_if<WideIntegerConstant>(&constantVariant))
        {
            value = llvm::ConstantInt::get(builder->getInt128Ty(), v->Value);
        }
        else if (auto* v = std::get_if<float>(&constantVariant))
        {
            value = llvm::ConstantFP::get(builder->getFloatTy(), *v);
        }
        else  if (auto* v = std::get_if<double>(&constantVariant))
        {
            double upConvert = *v;
            value = llvm::ConstantFP::get(builder->getDoubleTy(), *v);
        }
        else
        {
            LogError(std::format("CreateConstant encountered unsupported variant type (index {})", constantVariant.index()));
        }

        return value;
    }

llvm::Constant* LLVMBackend::CreateConstant(const std::string& typeName, const std::string& initialValue)
{
        llvm::Constant* value = nullptr;

        if (typeName == "char" || typeName == "i8" || typeName == "u8" || typeName == "c8")
        {
            int initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stoi(initialValue);
            }

            value = builder->getInt8(initValue);
        }
        else if (typeName == "short" || typeName == "i16" || typeName == "u16" || typeName == "c16")
        {
            int initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stoi(initialValue);
            }

            value = builder->getInt16(initValue);
        }
        else if (typeName == "int" || typeName == "i32" || typeName == "u32" || typeName == "c32")
        {
            int initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stoi(initialValue);
            }

            value = builder->getInt32(initValue);
        }
        else if (typeName == "long" || typeName == "ulong" || typeName == "i64" || typeName == "u64")
        {
            int initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stoi(initialValue);
            }

            // `long`/`ulong` narrow to the target's native width (32-bit on Windows/LLP64).
            if ((typeName == "long" || typeName == "ulong") && longBits_ == 32)
                value = builder->getInt32(initValue);
            else
                value = builder->getInt64(initValue);
        }
        else if (typeName == "wchar")
        {
            int initValue = initialValue.empty() ? 0 : std::stoi(initialValue);
            value = wcharBits_ == 16 ? builder->getInt16(initValue) : builder->getInt32(initValue);
        }
        else if (typeName == "i128" || typeName == "u128")
        {
            llvm::APInt valueBits(128, initialValue.empty() ? "0" : initialValue, 10);
            value = llvm::ConstantInt::get(builder->getInt128Ty(), valueBits);
        }
        else if (typeName == "float")
        {
            float initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stof(initialValue);
            }
            value = llvm::ConstantFP::get(builder->getFloatTy(), initValue);
        }
        else if (typeName == "double")
        {
            double initValue = 0;
            if (!initialValue.empty())
            {
                initValue = std::stoi(initialValue);
            }
            value = llvm::ConstantFP::get(builder->getDoubleTy(), initValue);
        }
        else if (typeName == "bool")
        {
            if (!initialValue.empty() && initialValue == "true")
            {
                value = builder->getTrue();
            }
            else
            {

                value = builder->getFalse();
            }
        }
        else if (typeName == "nullptr")
        {
            // create a i8 null pointer
            value = llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(builder->getInt8Ty()));
        }
        else
        {
            TypeAndValue displayType;
            displayType.TypeName = typeName;
            LogError(std::format("unknown type '{}'", SpellType(*this, displayType)));
            return nullptr;
        }

        return value;
    }

llvm::Value* LLVMBackend::CreateGlobalString(const std::string& name, const std::string& text)
{
        auto it = stringPool.find(text);
        if (it != stringPool.end())
            return it->second;

        // Pass module explicitly so CreateGlobalString doesn't dereference the builder's
        // (possibly null) insertion point to find the module.
        auto* gv = builder->CreateGlobalString(text, name, 0, module.get());
        stringPool[text] = gv;
        stringLiteralLenByPtr[gv] = (int32_t)text.size();
        stringLiteralGlobals_.insert(gv);
        return gv;
    }

llvm::Value* LLVMBackend::CreateGlobalEncodedString(const std::string& name,
                                                    const std::vector<uint32_t>& values,
                                                    unsigned width)
{
        auto* elementType = llvm::IntegerType::get(*context, width);
        std::vector<llvm::Constant*> elements;
        elements.reserve(values.size());
        for (uint32_t value : values)
            elements.push_back(llvm::ConstantInt::get(elementType, value));
        auto* arrayType = llvm::ArrayType::get(elementType, elements.size());
        auto* initializer = llvm::ConstantArray::get(arrayType, elements);
        auto* global = new llvm::GlobalVariable(*module, arrayType, true,
            llvm::GlobalValue::PrivateLinkage, initializer, name);
        global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        stringLiteralGlobals_.insert(global);
        return builder->CreateInBoundsGEP(arrayType, global,
            { builder->getInt32(0), builder->getInt32(0) });
    }

llvm::Value* LLVMBackend::CreateVectorOperation(Operation op, llvm::Value* left, llvm::Value* right,
                                       bool leftIsUnsigned, bool rightIsUnsigned)
{
        // Comparison signedness keeps its long-standing "either operand unsigned" rule; the
        // per-operand flags exist so a splatted scalar widens with its OWN signedness.
        bool isUnsigned = leftIsUnsigned || rightIsUnsigned;
        auto* lvt = llvm::dyn_cast<llvm::FixedVectorType>(left->getType());
        auto* rvt = llvm::dyn_cast<llvm::FixedVectorType>(right->getType());
        llvm::FixedVectorType* vt = lvt ? lvt : rvt;

        // A scalar splatted into the vector converts to the VECTOR operand's lane signedness.
        const bool laneUnsigned = lvt ? leftIsUnsigned : rightIsUnsigned;
        auto splat = [&](llvm::Value* scalar, bool srcIsUnsigned) -> llvm::Value*
        {
            return SplatScalarToVectorType(scalar, vt, srcIsUnsigned, laneUnsigned);
        };
        if (!lvt) left = splat(left, leftIsUnsigned);
        if (!rvt) right = splat(right, rightIsUnsigned);

        if (left->getType() != right->getType())
        {
            LogError("simd operands must have the same lane count and element type");
            return left;
        }

        bool isFloat = vt->getElementType()->isFloatingPointTy();
        switch (op)
        {
        case Operation::Add:      case Operation::AddAssignment:
            return isFloat ? builder->CreateFAdd(left, right) : builder->CreateAdd(left, right);
        case Operation::Subtract: case Operation::MinusAssignment:
            return isFloat ? builder->CreateFSub(left, right) : builder->CreateSub(left, right);
        case Operation::Multiply: case Operation::MultiplyAssignment:
            return isFloat ? builder->CreateFMul(left, right) : builder->CreateMul(left, right);
        case Operation::Divide:   case Operation::DivideAssignment:
            return isFloat ? builder->CreateFDiv(left, right)
                 : isUnsigned ? builder->CreateUDiv(left, right) : builder->CreateSDiv(left, right);
        // Comparisons -> <N x i1> mask. FP uses ordered predicates (a NaN lane compares false)
        // except '!=', which is unordered like the scalar operator; integers honour signedness.
        case Operation::Equal:
            return isFloat ? builder->CreateFCmpOEQ(left, right) : builder->CreateICmpEQ(left, right);
        case Operation::NotEqual:
            return isFloat ? builder->CreateFCmpUNE(left, right) : builder->CreateICmpNE(left, right);
        case Operation::Greater:
            return isFloat ? builder->CreateFCmpOGT(left, right)
                 : isUnsigned ? builder->CreateICmpUGT(left, right) : builder->CreateICmpSGT(left, right);
        case Operation::GreaterEqual:
            return isFloat ? builder->CreateFCmpOGE(left, right)
                 : isUnsigned ? builder->CreateICmpUGE(left, right) : builder->CreateICmpSGE(left, right);
        case Operation::Less:
            return isFloat ? builder->CreateFCmpOLT(left, right)
                 : isUnsigned ? builder->CreateICmpULT(left, right) : builder->CreateICmpSLT(left, right);
        case Operation::LessEqual:
            return isFloat ? builder->CreateFCmpOLE(left, right)
                 : isUnsigned ? builder->CreateICmpULE(left, right) : builder->CreateICmpSLE(left, right);
        default:
            LogError("simd supports + - * / and comparisons == != < <= > >= (other operators are not yet supported)");
            return left;
        }
    }

llvm::Value* LLVMBackend::SplatToSimd(llvm::Value* scalar, const TypeAndValue& tv, bool srcIsUnsigned)
{
        // BACKSTOP, not the primary guard: the sole caller already proves the slot lowers to a
        // vector. An unchecked cast here aborted the compiler with no diagnostic on `simd<T,N>*`.
        auto* vecTy = llvm::dyn_cast_or_null<llvm::FixedVectorType>(GetType(tv));
        if (vecTy == nullptr)
        {
            // Spell the whole declared shape - pointer AND array - so the message is true of
            // every slot kind that can reach here, not just the pointer one. LogError throws.
            TypeAndValue displayType = tv;
            displayType.Pointer = false;
            displayType.PointerDepth = 0;
            displayType.ElemPointer = false;
            std::string decl = std::format("simd<{},{}>",
                SpellType(*this, displayType), tv.SimdLanes);
            if (tv.Pointer) decl += tv.ElemPointer ? "**" : "*";
            if (tv.ConstArraySize > 0) decl += std::format("[{}]", tv.ConstArraySize);
            LogError(std::format(
                "cannot splat a scalar into '{}' - it does not name simd vector storage", decl));
            return scalar;
        }
        return SplatScalarToVectorType(scalar, vecTy, srcIsUnsigned, tv.IsUnsignedInteger() != -1);
    }

llvm::Value* LLVMBackend::SplatScalarToVectorType(llvm::Value* scalar, llvm::FixedVectorType* vecTy,
                                                  bool srcIsUnsigned, bool destUnsigned)
{
        scalar = ConvertScalarToType(scalar, vecTy->getElementType(), srcIsUnsigned, destUnsigned);
        return builder->CreateVectorSplat(vecTy->getElementCount(), scalar);
    }

llvm::Value* LLVMBackend::ConvertScalarToType(llvm::Value* scalar, llvm::Type* target, bool srcIsUnsigned, bool destUnsigned)
{
        RefuseImplicitFloatToInt(scalar, target, destUnsigned);
        RefuseNarrowingBraceConstant(scalar, srcIsUnsigned, target, destUnsigned);
        scalar = Upconvert(scalar, target, srcIsUnsigned);
        if (scalar->getType() != target)
            scalar = CreateCast(scalar, target, false, destUnsigned);
        return scalar;
    }

std::string LLVMBackend::FindFunctionSourceName(const llvm::Function* fn) const
{
        if (fn == nullptr)
            for (const auto& [name, overloads] : functionTable)
                for (const auto& sym : overloads)
                    if (sym.Function == nullptr)
                        return sym.SourceName.empty() ? name : sym.SourceName;
        std::string key;
        if (const FunctionSymbol* sym = FindSymbolForFunction(fn, &key))
            return sym->SourceName.empty() ? key : sym->SourceName;
        return fn->getName().str();
    }

std::string LLVMBackend::BareFunctionValueDiagnostic(const llvm::Function* fn) const
{
        const std::string sourceName = FindFunctionSourceName(fn);
        const std::string name = SpellQualifiedFunctionName(*this, sourceName);
        return std::format(
            "'{}' is a function used as a value - did you mean '{}()'? (a bare function name is only valid as a function<T> value)",
            name, name);
    }

void LLVMBackend::RejectBareFunctionValue(llvm::Value* value) const
{
        if (value == nullptr)
            return;
        if (auto* fn = llvm::dyn_cast<llvm::Function>(value))
            LogError(BareFunctionValueDiagnostic(fn));
    }

bool LLVMBackend::IsPlainStructOperand(llvm::Value* v)
{
        auto* st = v ? llvm::dyn_cast<llvm::StructType>(v->getType()) : nullptr;
        if (!st) return false;
        if (st->isLiteral() || !st->hasName()) return true;
        std::string n = st->getName().str();
        return n != "__iface_fat_ptr" && n != "__closure_fat_ptr";
    }

bool LLVMBackend::IsProvableNonHeapAddressSource(const NamedVariable& source)
{
        if (source.Primary != nullptr) return IsProvableNonHeapAddress(source.Primary);
        auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(source.Storage);
        return slot != nullptr && slot->getAllocatedType()->isArrayTy();
    }

bool LLVMBackend::IsProvableNonHeapAddress(llvm::Value* value)
{
        if (value == nullptr || !value->getType()->isPointerTy())
            return false;
        llvm::Value* base = value->stripPointerCasts();
        // Walk GEP bases; stripInBoundsOffsets is not used since a non-constant index still
        // keeps the address inside the same stack/global object.
        while (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(base))
            base = gep->getPointerOperand()->stripPointerCasts();
        return llvm::isa<llvm::AllocaInst>(base) || llvm::isa<llvm::GlobalVariable>(base);
    }

bool LLVMBackend::RejectMoveParamFromNonHeapAddress(const DeferredText& functionName,
        const std::string& paramName, llvm::Value* value)
{
        if (!IsProvableNonHeapAddress(value)) return false;
        LogNonHeapMoveArgument(functionName, paramName);
        return true;
}

void LLVMBackend::LogNonHeapMoveArgument(const std::string& functionName, const std::string& paramName)
{
        LogErrorMessage(
            "call to '{}': cannot pass the address of a stack or global value to {} "
            "parameter '{}' - it takes ownership and frees the pointee at scope exit, "
            "but neither is heap-allocated and freeing it is undefined. Use '{}' to "
            "allocate on the heap, or drop '{}' if the callee only borrows.",
            { functionName, "'move'", paramName, "new", "new" });
}

// A method result on an owning temporary's own receiver (`makeBox().t`) or a unique field borrow keeps
// the owner's own diagnostics. A unique<T> accessor (`h.u.get()`) has none: its result is a borrow.
bool LLVMBackend::DirectCallIsDerivedFromTemp(const llvm::CallBase* call,
        const FunctionSymbol* symbol, const llvm::Function* fn) const
{
        // A pass-through of an owning temporary (`rwPassthru(makeBox().t)`) keeps its own diagnostics.
        if (FindPendingLaunderTempUniqueField(call) != nullptr
            || FindLaunderedTempUniqueField(call) != nullptr) return true;
        const int passed = symbol->ReturnsSingleParameterIndex;
        if (passed >= 0 && static_cast<unsigned>(passed) < call->arg_size())
        {
            llvm::Value* source = call->getArgOperand(static_cast<unsigned>(passed));
            if (IsOwningPtrTempValue(source) || IsMovedOutPtrValue(source)
                || IsOwnedNewTemp(source)
                || FindPendingLaunderTempUniqueField(source) != nullptr) return true;
        }
        if (!symbol->IsMethod) return false;
        if (FindUniqueFieldBorrowReturn(fn) != nullptr) return true;
        if (call->arg_size() == 0) return false;
        llvm::Value* receiver = call->getArgOperand(0);
        return IsOwningPtrTempValue(receiver) || IsMovedOutPtrValue(receiver)
            || IsOwnedNewTemp(receiver);
}

// Display name of the callee when a direct call returns a borrow; empty when it owns or is unknown.
std::string LLVMBackend::BorrowedCallResultName(const llvm::CallBase* call) const
{
        const llvm::Function* fn = call != nullptr ? call->getCalledFunction() : nullptr;
        if (fn == nullptr) return {};
        // A raw read the compiler synthesizes off a unique slot is that slot's owned pointer, not a borrow.
        if (call->hasMetadata("cflat.core-unique.raw-read")) return {};
        const FunctionSymbol* symbol = FindSymbolForFunction(fn);
        if (symbol == nullptr || symbol->IsCxx || symbol->External
            || !symbol->ReturnType.Pointer || symbol->ReturnType.IsMove
            || symbol->ReturnsInferredOwned
            || DisplayDiagnosticName(symbol->SourceName).starts_with("operator new")
            || DirectCallIsDerivedFromTemp(call, symbol, fn))
            return {};
        return DisplayDiagnosticName(symbol->SourceName);
}

bool LLVMBackend::IsCoreUniqueRawGetter(const FunctionSymbol* symbol) const
{
        return symbol != nullptr && symbol->IsMethod && !symbol->Parameters.empty()
            && symbol->SourceName.ends_with("get")
            && DisplayDiagnosticName(symbol->SourceName) == "get"
            && IsCoreUniqueType(symbol->Parameters.front().TypeName);
}

void LLVMBackend::MarkJoinTempSlot(llvm::Value* slot)
{
        if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(slot))
            alloca->setMetadata("cflat.join-temp", llvm::MDNode::get(alloca->getContext(), {}));
}

// The local, parameter or global an owner is reached from: field steps and pointer reads stripped.
static const llvm::Value* BorrowOwnerRoot(const llvm::Value* address)
{
        for (int hop = 0; address != nullptr && hop < 8; hop++)
        {
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address))
                address = gep->getPointerOperand();
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(address))
                address = load->getPointerOperand();
            else
                break;
        }
        return address;
}

// False for an instruction that cannot release or re-own anything an owner holds. A plain store of a
// local only records the slot, which matters when that slot is the owner itself.
bool LLVMBackend::MayDisturbBorrowOwner(const llvm::Instruction& inst,
        std::unordered_set<const llvm::Value*>& storedSlots, int depth)
{
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst))
        {
            if (llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))
            {
                storedSlots.insert(store->getPointerOperand());
                return false;
            }
            const llvm::Type* type = store->getValueOperand()->getType();
            return type->isPointerTy() || type->isAggregateType();
        }
        if (const auto* memory = llvm::dyn_cast<llvm::MemIntrinsic>(&inst))
        {
            if (!llvm::isa<llvm::AllocaInst>(memory->getRawDest())) return true;
            storedSlots.insert(memory->getRawDest());
            return false;
        }
        if (llvm::isa<llvm::IntrinsicInst>(&inst)) return false;
        if (llvm::isa<llvm::AtomicRMWInst>(&inst) || llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) return true;
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) return false;
        const llvm::Function* fn = call->getCalledFunction();
        const FunctionSymbol* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
        // `new T(b)` allocates between the write of `b` and its read, and replacing an owning raw
        // local frees its old block; a user's own operator is user code like any other call.
        if (IsCoreUniqueRawGetter(symbol)
            || (symbol != nullptr && symbol->IsCoreLibraryFunction
                && (symbol->SourceName == "operator new" || symbol->SourceName == "operator delete")))
            return false;
        // A variadic C function handed no pointer but literals (printf of a field).
        if (symbol != nullptr && symbol->External && !symbol->IsCxx && fn->isVarArg())
            return std::ranges::any_of(call->args(), [](const llvm::Use& use) {
                const llvm::Value* arg = use.get();
                return arg->getType()->isPointerTy()
                    && (!llvm::isa<llvm::Constant>(arg) || llvm::isa<llvm::Function>(arg)); });
        // A body that only reads and writes scalars (a counting destructor) cannot drop an owner.
        return fn == nullptr || !FunctionCannotDisturb(fn, depth + 1);
}

// Instructions one proof may visit; over budget is unproven, which accepts the program.
static constexpr size_t kBorrowWalkBudget = 4096;
// And for all the sinks of one function, so many sinks of one long body stay linear.
static constexpr size_t kBorrowFunctionBudget = 1 << 18;

bool LLVMBackend::BorrowBudgetSpent(const llvm::Function* fn)
{
        if (borrowBudgetFunction_ != fn)
        {
            borrowBudgetFunction_ = fn;
            borrowBudgetUsed_ = 0;
        }
        return borrowBudgetUsed_ > kBorrowFunctionBudget;
}

// Releasing the old value of the raw local being written, through a destructor not yet emitted.
static bool ReleasesReplacedValue(const llvm::Instruction& inst, const llvm::Value* replaced)
{
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (replaced == nullptr || call == nullptr || call->arg_size() != 1) return false;
        const llvm::Function* fn = call->getCalledFunction();
        const llvm::Value* old = call->getArgOperand(0);
        if (const auto* element = llvm::dyn_cast<llvm::GetElementPtrInst>(old))
            old = element->getPointerOperand();
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(old);
        return fn != nullptr && fn->isDeclaration() && load != nullptr
            && load->hasMetadata("cflat.own-release-read") && load->getPointerOperand() == replaced;
}

// `first` is above `later` in their block. Walks back: comesBefore renumbers the whole block
// after every insertion, which is quadratic over many sinks of one long body.
static bool IsAboveInBlock(const llvm::Instruction* first, const llvm::Instruction* later)
{
        if (first->getParent() != later->getParent()) return false;
        auto it = later->getIterator();
        for (size_t hop = 0; it != later->getParent()->begin() && hop < kBorrowWalkBudget; hop++)
            if (&*--it == first) return true;
        return false;
}

bool LLVMBackend::DisturbedBetween(const llvm::Instruction* from, const llvm::Instruction* to,
        std::unordered_set<const llvm::Value*>& storedSlots, const llvm::Value* replaced)
{
        if (from == nullptr || to == nullptr || from->getFunction() != to->getFunction()) return true;
        // Blocks `from` reaches without passing `to`: a join's other arm is not on the way.
        std::unordered_set<const llvm::BasicBlock*> ahead{ from->getParent() };
        if (!IsAboveInBlock(from, to))
        {
            std::vector<const llvm::BasicBlock*> next{ from->getParent() };
            while (!next.empty())
            {
                const llvm::BasicBlock* block = next.back();
                next.pop_back();
                // A block still being emitted has no successors yet.
                if ((block == to->getParent() && block != from->getParent())
                    || block->empty() || !block->back().isTerminator())
                    continue;
                for (const llvm::BasicBlock* succ : llvm::successors(block))
                    if (ahead.insert(succ).second) next.push_back(succ);
                if (ahead.size() > kBorrowWalkBudget) return true;
            }
        }
        size_t visited = 0;
        std::unordered_set<const llvm::BasicBlock*> seen;
        std::vector<std::pair<const llvm::BasicBlock*, const llvm::Instruction*>> work{ { to->getParent(), to } };
        while (!work.empty())
        {
            auto [block, stop] = work.back();
            work.pop_back();
            auto it = stop != nullptr ? stop->getIterator() : block->end();
            bool reached = false;
            while (!reached && it != block->begin())
            {
                const llvm::Instruction& inst = *--it;
                reached = &inst == from;
                if (reached) break;
                borrowBudgetUsed_++;
                if (++visited > kBorrowWalkBudget) return true;
                if (!ReleasesReplacedValue(inst, replaced) && MayDisturbBorrowOwner(inst, storedSlots))
                    return true;
            }
            if (reached) continue;
            for (const llvm::BasicBlock* pred : llvm::predecessors(block))
                if (ahead.contains(pred) && seen.insert(pred).second) work.push_back({ pred, nullptr });
        }
        return false;
}

// Nothing in the body can release or re-own what an owner holds.
bool LLVMBackend::FunctionCannotDisturb(const llvm::Function* fn, int depth)
{
        if (depth > 1 || fn->isDeclaration() || !FunctionBodyIsComplete(fn)) return false;
        // A callee scanned while judging one instruction is kept tiny, so a walk stays cheap.
        const size_t budget = depth > 0 ? 64 : kBorrowWalkBudget;
        std::unordered_set<const llvm::Value*> storedSlots;
        size_t visited = 0;
        for (const llvm::BasicBlock& block : *fn)
            for (const llvm::Instruction& inst : block)
                if (++visited > budget || MayDisturbBorrowOwner(inst, storedSlots, depth))
                    return false;
        return true;
}

// The value was borrowed, and nothing on the way to `use` can have dropped its owner.
bool LLVMBackend::BorrowStillHeld(const BorrowProof& proof, const llvm::Value* value,
        const llvm::Instruction* use, const llvm::Value* replaced)
{
        std::unordered_set<const llvm::Value*> storedSlots;
        if (const auto* made = llvm::dyn_cast<llvm::Instruction>(value))
            if (made != use && DisturbedBetween(made, use, storedSlots, replaced)) return false;
        return std::ranges::none_of(proof.OwnerRoots,
            [&](const llvm::Value* root) { return storedSlots.contains(root); });
}

// A join: `everyArm` needs a proof from each non-null arm, else one proven arm answers.
LLVMBackend::BorrowProof LLVMBackend::ProveJoinArms(
        const std::vector<std::pair<const llvm::Value*, const llvm::Instruction*>>& arms,
        bool copy, int depth, bool everyArm)
{
        const BorrowProof unproven;
        BorrowProof merged;
        for (const auto& [value, use] : arms)
        {
            if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value);
                constant != nullptr && constant->isNullValue())
                continue;
            BorrowProof arm = ProveBorrow(value, copy, depth + 1, everyArm);
            const bool held = arm.Proven && BorrowStillHeld(arm, value, use);
            if (held && !everyArm) return arm;
            if (!held && everyArm) return unproven;
            if (!held) continue;
            if (merged.Callee.empty()) merged.Callee = arm.Callee;
            merged.Proven = true;
            merged.OwnerRoots.append(arm.OwnerRoots.begin(), arm.OwnerRoots.end());
        }
        return merged;
}

bool LLVMBackend::HoldsUnlentOwner(const llvm::Value* receiver, const llvm::Instruction& use)
{
        // A named slot is tagged, so a re-check after its scope closed still knows it.
        const auto unnamed = [&](const llvm::Value* storage) {
            auto* alloca = const_cast<llvm::AllocaInst*>(llvm::dyn_cast<llvm::AllocaInst>(storage));
            if (alloca == nullptr || alloca->hasMetadata("cflat.owner-slot")
                || alloca->hasMetadata("cflat.join-temp"))
                return false;
            if (FindVariableByStorage(alloca) == nullptr) return true;
            alloca->setMetadata("cflat.owner-slot", llvm::MDNode::get(*context, {}));
            return false;
        };
        if (!unnamed(receiver)) return false;
        const llvm::StoreInst* parked = nullptr;
        for (const llvm::Instruction* inst = use.getPrevNode(); inst != nullptr && parked == nullptr;
             inst = inst->getPrevNode())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
                store != nullptr && store->getPointerOperand() == receiver)
                parked = store;
        // Only a plain read of a live slot lends; a call result or a temporary's field does not.
        const auto* taken = parked != nullptr
            ? llvm::dyn_cast<llvm::LoadInst>(parked->getValueOperand()) : nullptr;
        if (taken == nullptr || taken->getParent() != parked->getParent()) return true;
        const llvm::Value* base = taken->getPointerOperand();
        while (const auto* field = llvm::dyn_cast<llvm::GEPOperator>(base))
            base = field->getPointerOperand();
        if (unnamed(base)) return true;
        for (const llvm::Instruction* inst = taken->getNextNode(); inst != parked; inst = inst->getNextNode())
            if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
                store != nullptr && store->getPointerOperand() == taken->getPointerOperand()
                && llvm::isa<llvm::ConstantAggregateZero>(store->getValueOperand()))
                return true;
        return false;
}

static constexpr unsigned kAnyField = ~0u;   // `this` itself, or an object handed over whole
// Values one owner walk may place; a longer chain is unplaced, which accepts the program.
static constexpr size_t kOwnerWalkBudget = 256;

// Whether destroying a `type` can give out what `field` holds: its own written destructor, or the
// written destructor of another member, which can reach the field through a back pointer.
bool LLVMBackend::TypeDestructorMayGiveUp(const llvm::Type* type, unsigned field,
        std::set<std::pair<const llvm::Type*, unsigned>>& cleared)
{
        while (const auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(type))
            type = array->getElementType();
        const auto* record = llvm::dyn_cast_or_null<llvm::StructType>(type);
        // Marked before the members are asked: `list<K>` inside K comes back here.
        if (record == nullptr || !record->hasName() || !cleared.insert({ type, field }).second) return false;
        const std::string name = record->getName().str();
        // Library owners (unique<T>, list<T>, std::, the synthesized string and closure teardown).
        if (name.starts_with("std.") || name == "string" || name == "__closure_fat_ptr") return false;
        const auto found = dataStructures.find(name);
        if (found == dataStructures.end()) return false;
        const llvm::Function* dtor = found->second.Destructor;
        const auto generic = gts.genericAggregateInstances.find(name);
        if (generic != gts.genericAggregateInstances.end())
        {
            if (gts.coreGenericTemplates.count(generic->second.templateName) != 0)
            {
                // A library member destroys its elements, so their destructors run with the owner's.
                if (field != kAnyField) return false;
                return std::ranges::any_of(generic->second.typeArgs, [&](const std::string& arg) {
                    const auto element = dataStructures.find(arg);
                    return element != dataStructures.end()
                        && TypeDestructorMayGiveUp(element->second.StructType, kAnyField, cleared); });
            }
            if (dtor != nullptr) return true;   // a user generic is not judged
        }
        else if (dtor != nullptr)
        {
            const FunctionSymbol* symbol = FindSymbolForFunction(dtor);
            if (symbol != nullptr && symbol->IsCoreLibraryFunction) return false;
            if ((symbol != nullptr && symbol->IsCxx) || !FunctionBodyIsComplete(dtor)
                || DestructorBodyGivesUp(dtor, field))
                return true;
        }
        for (unsigned i = 0; i < record->getNumElements(); i++)
            if (i != field && TypeDestructorMayGiveUp(record->getElementType(i), kAnyField, cleared))
                return true;
        return false;
}

// A flag only matters if somebody reads it, and for a value that dies with its owner that reader is
// the destructor: ask the owner's TYPE whether it can hand the field out. Every object the address
// can be reached through is asked; an address the walk cannot place counts as yes.
bool LLVMBackend::DestructorMayGiveUp(const llvm::Value* address)
{
        std::vector<const llvm::Value*> work;
        std::unordered_set<const llvm::Value*> seen;
        std::set<std::pair<const llvm::Type*, unsigned>> cleared;
        const auto reach = [&](const llvm::Value* value) {
            if (seen.insert(value).second) work.push_back(value);
        };
        const auto gepGivesUp = [&](const llvm::GEPOperator* gep) {
            for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
                if (const llvm::StructType* type = it.getStructTypeOrNull())
                    if (const auto* field = llvm::dyn_cast<llvm::ConstantInt>(it.getOperand());
                        field != nullptr && TypeDestructorMayGiveUp(type,
                            static_cast<unsigned>(field->getZExtValue()), cleared))
                        return true;
            return false;
        };
        // Everything a local pointer, pointer array or pointer member was given. False when the
        // local is written some other way, so what it points at cannot be told.
        const auto reachStored = [&](const llvm::AllocaInst* local) {
            std::vector<const llvm::Value*> places{ local };
            bool given = false;
            for (size_t i = 0; i < places.size() && places.size() <= kOwnerWalkBudget; i++)
                for (const llvm::User* user : places[i]->users())
                {
                    borrowBudgetUsed_++;
                    if (llvm::isa<llvm::LoadInst>(user)) continue;
                    if (llvm::isa<llvm::GEPOperator>(user)) { places.push_back(user); continue; }
                    if (llvm::isa<llvm::MemTransferInst>(user)) return false;
                    if (llvm::isa<llvm::IntrinsicInst>(user)) continue;
                    // Default construction in place gives the object nothing of the caller's.
                    if (const auto* made = llvm::dyn_cast<llvm::CallBase>(user);
                        made != nullptr && made->arg_size() == 1
                        && made->paramHasAttr(0, llvm::Attribute::StructRet))
                        continue;
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    if (store == nullptr || store->getValueOperand() == places[i]) return false;
                    const llvm::Value* value = store->getValueOperand();
                    if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value);
                        constant != nullptr && constant->isNullValue())
                        continue;
                    if (value->getType()->isAggregateType())
                    {
                        if (const auto* made = llvm::dyn_cast<llvm::CallBase>(value);
                            made != nullptr && made->arg_size() == 0)
                            continue;
                        // `S t = s;`: the copy holds what the other local was given.
                        const auto* copied = llvm::dyn_cast<llvm::LoadInst>(value);
                        const llvm::Value* source = copied != nullptr ? copied->getPointerOperand() : nullptr;
                        if (source == nullptr || !llvm::isa<llvm::AllocaInst>(source)) return false;
                        if (std::ranges::find(places, source) == places.end()) places.push_back(source);
                        continue;
                    }
                    if (!value->getType()->isPointerTy()) continue;
                    given = true;
                    reach(value);
                }
            return given && places.size() <= kOwnerWalkBudget;
        };
        reach(address);
        for (size_t i = 0; i < work.size(); i++)
        {
            borrowBudgetUsed_++;
            if (work.size() > kOwnerWalkBudget) return true;
            const llvm::Value* value = work[i];
            // A parameter's owner stays the caller's, and a local object is its own.
            if (llvm::isa<llvm::Argument>(value) || llvm::isa<llvm::AllocaInst>(value)
                || llvm::isa<llvm::ConstantPointerNull>(value) || llvm::isa<llvm::UndefValue>(value))
                continue;
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
            {
                if (gepGivesUp(gep)) return true;
                reach(gep->getPointerOperand());
            }
            else if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(value))
            {
                // A constant GEP at offset zero folds to the global itself.
                if (i == 0 && TypeDestructorMayGiveUp(global->getValueType(), 0, cleared)) return true;
            }
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                const llvm::Value* from = load->getPointerOperand();
                for (int hop = 0; hop < 16; hop++)
                {
                    const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(from);
                    if (gep == nullptr) break;
                    if (gepGivesUp(gep)) return true;
                    from = gep->getPointerOperand();
                }
                if (const auto* local = llvm::dyn_cast<llvm::AllocaInst>(from))
                {
                    if (!reachStored(local)) return true;
                }
                else
                    reach(from);
            }
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            {
                for (const llvm::Use& arm : phi->incoming_values()) reach(arm.get());
            }
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            {
                reach(select->getTrueValue());
                reach(select->getFalseValue());
            }
            else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            {
                const llvm::Function* fn = call->getCalledFunction();
                const FunctionSymbol* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
                if (symbol == nullptr) return true;   // a stored callback or interface: unknown
                if (IsCoreUniqueRawGetter(symbol) && call->arg_size() == 1)
                {
                    reach(call->getArgOperand(0));
                    continue;
                }
                // Fresh storage has no owner above it.
                if (symbol->ReturnType.IsMove || symbol->ReturnsInferredOwned
                    || (symbol->IsCoreLibraryFunction && symbol->SourceName == "operator new")
                    || (symbol->External && (symbol->SourceName == "malloc" || symbol->SourceName == "calloc")))
                    continue;
                // Otherwise the result may point into anything the callee was handed.
                bool handed = false;
                for (const llvm::Use& use : call->args())
                {
                    const llvm::Value* arg = use.get();
                    const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(arg);
                    if (!arg->getType()->isPointerTy() || (global != nullptr && global->isConstant())
                        || llvm::isa<llvm::ConstantPointerNull>(arg))
                        continue;
                    handed = true;
                    const llvm::Type* whole = nullptr;
                    if (const auto* local = llvm::dyn_cast<llvm::AllocaInst>(arg))
                        whole = local->getAllocatedType();
                    else if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(arg))
                        whole = gep->getResultElementType();
                    else if (global != nullptr)
                        whole = global->getValueType();
                    if (TypeDestructorMayGiveUp(whole, kAnyField, cleared)) return true;
                    reach(arg);
                }
                if (!handed) return true;
                for (const TypeAndValue& param : symbol->Parameters)
                    if (const auto found = dataStructures.find(param.TypeName);
                        found != dataStructures.end()
                        && TypeDestructorMayGiveUp(found->second.StructType, kAnyField, cleared))
                        return true;
            }
            else
                return true;
        }
        return false;
}

// The body releases or moves out `field`, stores a pointer into it, or passes it (or `this`) to
// something that can. Reading, printing and counting do not.
bool LLVMBackend::DestructorBodyGivesUp(const llvm::Function* dtor, unsigned field)
{
        // {value reached from `this`, the field it came through}
        std::vector<std::pair<const llvm::Value*, unsigned>> work;
        std::unordered_set<const llvm::Value*> seen;
        const auto reach = [&](const llvm::Value* value, unsigned from) {
            if (seen.insert(value).second) work.push_back({ value, from });
        };
        if (dtor->arg_size() == 0) return true;
        reach(dtor->getArg(0), kAnyField);
        for (size_t i = 0; i < work.size(); i++)
        {
            const auto [value, from] = work[i];
            const bool relevant = field == kAnyField || from == kAnyField || from == field;
            const auto* spill = llvm::dyn_cast<llvm::AllocaInst>(value);
            for (const llvm::User* user : value->users())
            {
                borrowBudgetUsed_++;
                if (work.size() > kBorrowWalkBudget) return true;
                if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(user))
                {
                    unsigned picked = from;
                    if (from == kAnyField && gep->getNumIndices() >= 2)
                        if (const auto* index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(2)))
                            picked = static_cast<unsigned>(index->getZExtValue());
                    reach(user, picked);
                }
                else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
                {
                    const llvm::Type* type = load->getType();
                    if (type->isPointerTy() || type->isAggregateType()) reach(load, from);
                }
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
                {
                    const llvm::Type* type = store->getValueOperand()->getType();
                    if (store->getValueOperand() == value)
                    {
                        if (llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))
                            reach(store->getPointerOperand(), from);
                        else if (relevant && spill == nullptr)
                            return true;   // the pointer leaves the object
                    }
                    else if (spill == nullptr && relevant
                        && (type->isPointerTy() || type->isAggregateType()))
                        return true;
                }
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user))
                {
                    const llvm::Function* fn = call->getCalledFunction();
                    const FunctionSymbol* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
                    if (llvm::isa<llvm::MemIntrinsic>(call) && relevant) return true;
                    if (llvm::isa<llvm::IntrinsicInst>(call)) continue;
                    // printf and friends only read what they are handed.
                    if (symbol != nullptr && symbol->External && !symbol->IsCxx && fn->isVarArg()) continue;
                    if (symbol != nullptr && symbol->External && symbol->SourceName == "free") continue;
                    if (fn == nullptr) return true;   // a stored callback or interface: unknown
                    // `u = nullptr` frees the value; it hands nothing out.
                    if (symbol != nullptr && call->arg_size() >= 2 && !symbol->Parameters.empty()
                        && llvm::isa<llvm::ConstantPointerNull>(call->getArgOperand(1))
                        && IsCoreUniqueType(symbol->Parameters.front().TypeName)
                        && DisplayDiagnosticName(symbol->SourceName) == "reset")
                        continue;
                    if (IsCoreUniqueRawGetter(symbol)) reach(call, from);
                    else if (symbol != nullptr && symbol->IsCoreLibraryFunction
                        && (symbol->SourceName == "operator new" || symbol->SourceName == "operator delete"))
                        continue;
                    else if (relevant && !FunctionCannotDisturb(fn))
                        return true;
                    else if (call->getType()->isPointerTy())
                        reach(call, from);
                }
                else if (llvm::isa<llvm::CastInst>(user) || llvm::isa<llvm::PHINode>(user)
                    || llvm::isa<llvm::SelectInst>(user) || llvm::isa<llvm::ExtractValueInst>(user)
                    || llvm::isa<llvm::InsertValueInst>(user))
                    reach(user, from);
            }
        }
        return false;
}

LLVMBackend::BorrowProof LLVMBackend::ProveBorrow(const llvm::Value* value, bool copy, int depth,
        bool everyArm)
{
        BorrowProof proof;
        if (value == nullptr || depth > 8) return proof;
        // Joins: a sink argument written as a join needs one borrowed arm, a stored one needs all.
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            std::vector<std::pair<const llvm::Value*, const llvm::Instruction*>> arms;
            for (unsigned i = 0; i < phi->getNumIncomingValues(); i++)
                arms.push_back({ phi->getIncomingValue(i), phi->getIncomingBlock(i)->getTerminator() });
            return ProveJoinArms(arms, copy, depth, everyArm);
        }
        if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return ProveJoinArms({ { select->getTrueValue(), select }, { select->getFalseValue(), select } },
                copy, depth, everyArm);
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(value))
        {
            const llvm::Function* fn = call->getCalledFunction();
            const FunctionSymbol* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
            if (symbol == nullptr || symbol->IsCxx || symbol->External || !call->getType()->isPointerTy())
                return proof;
            if (IsCoreUniqueRawGetter(symbol) && call->arg_size() == 1)
            {
                // `return move w` or a temporary's owner parked for `get`: not a proven loan.
                if (HoldsUnlentOwner(call->getArgOperand(0), *call)
                    || DestructorMayGiveUp(call->getArgOperand(0)))
                    return proof;
                const bool rawRead = call->hasMetadata("cflat.core-unique.raw-read");
                if (rawRead && !copy) return proof;
                proof.Proven = true;
                if (!rawRead) proof.Callee = "get";
                proof.OwnerRoots.push_back(BorrowOwnerRoot(call->getArgOperand(0)));
                return proof;
            }
            if (symbol->ReturnType.IsMove || symbol->ReturnsInferredOwned) return proof;
            // A pass-through borrows exactly what its argument borrows, unless its body or a later
            // argument can drop the owner.
            const int passed = symbol->ReturnsSingleParameterIndex;
            if (passed >= 0 && static_cast<unsigned>(passed) < call->arg_size()
                && ParameterIsExactlyReturned(const_cast<llvm::Function*>(fn), passed))
            {
                const llvm::Value* lent = call->getArgOperand(passed);
                BorrowProof through = ProveBorrow(lent, true, depth + 1, true);
                if (!through.Proven || !FunctionCannotDisturb(fn) || !BorrowStillHeld(through, lent, call))
                    return proof;
                return through;
            }
            if (!FunctionReturnsProvenBorrow(fn, depth)) return proof;
            for (const llvm::Use& use : call->args())
            {
                if (!use->getType()->isPointerTy()) continue;
                // `w.inner.ref()`: an owner further out than the getter's `this`.
                if (DestructorMayGiveUp(use.get())) return BorrowProof();
                proof.OwnerRoots.push_back(BorrowOwnerRoot(use.get()));
            }
            proof.Proven = true;
            proof.Callee = DisplayDiagnosticName(symbol->SourceName);
            return proof;
        }
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        if (load == nullptr || !load->getType()->isPointerTy()) return proof;
        const llvm::Value* address = load->getPointerOperand();
        if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address))
        {
            if (!slot->hasMetadata("cflat.join-temp"))
                return ProveBorrowedSlot(slot, load, depth + 1);
            std::vector<std::pair<const llvm::Value*, const llvm::Instruction*>> arms;
            for (const llvm::User* user : slot->users())
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getPointerOperand() == slot)
                    arms.push_back({ store->getValueOperand(), store });
            return ProveJoinArms(arms, copy, depth, everyArm);
        }
        // `unique T*` is stored as core unique<T>: reading its pointer word borrows from that owner.
        const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address);
        if (!copy || gep == nullptr || gep->getNumIndices() != 2 || !gep->hasAllZeroIndices()) return proof;
        const auto* owner = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
        if (owner == nullptr || !owner->hasName() || !IsCoreUniqueType(owner->getName().str())) return proof;
        if (DestructorMayGiveUp(address)) return proof;
        const llvm::Value* root = BorrowOwnerRoot(address);
        const llvm::Value* base = gep->getPointerOperand();
        while (const auto* field = llvm::dyn_cast<llvm::GEPOperator>(base))
            base = field->getPointerOperand();
        // An unnamed temporary is where `move h.w` parks what it took, or a temporary's own field
        // (the temporary-field checks answer that one): neither is proven a borrow here.
        if (auto* holder = const_cast<llvm::AllocaInst*>(llvm::dyn_cast<llvm::AllocaInst>(base));
            holder != nullptr && !holder->hasMetadata("cflat.owner-slot"))
        {
            if (FindVariableByStorage(holder) == nullptr) return proof;
            holder->setMetadata("cflat.owner-slot", llvm::MDNode::get(*context, {}));
        }
        // A local owner already emptied (`move u`, `u.release()`) lends nothing.
        if (const auto* local = llvm::dyn_cast<llvm::AllocaInst>(gep->getPointerOperand()))
        {
            std::vector<std::pair<const llvm::BasicBlock*, const llvm::Instruction*>> work{
                { load->getParent(), load } };
            std::unordered_set<const llvm::BasicBlock*> seen;
            size_t visited = 0;
            while (!work.empty())
            {
                auto [block, stop] = work.back();
                work.pop_back();
                auto it = stop != nullptr ? stop->getIterator() : block->end();
                bool settled = false;
                while (!settled && it != block->begin())
                {
                    const llvm::Instruction* inst = &*--it;
                    borrowBudgetUsed_++;
                    if (++visited > kBorrowWalkBudget) return proof;
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(inst);
                        store != nullptr && store->getPointerOperand() == local)
                    {
                        const auto* constant = llvm::dyn_cast<llvm::Constant>(store->getValueOperand());
                        if (constant != nullptr && constant->isNullValue()) return proof;
                        settled = true;
                    }
                    else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(inst);
                             call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call))
                    {
                        const llvm::Function* fn = call->getCalledFunction();
                        if (!IsCoreUniqueRawGetter(fn != nullptr ? FindSymbolForFunction(fn) : nullptr)
                            && std::ranges::any_of(call->args(),
                                   [&](const llvm::Use& use) { return use.get() == local; }))
                            return proof;
                    }
                }
                if (!settled)
                    for (const llvm::BasicBlock* pred : llvm::predecessors(block))
                        if (seen.insert(pred).second) work.push_back({ pred, nullptr });
            }
        }
        proof.Proven = true;
        proof.OwnerRoots.push_back(root);
        return proof;
}

LLVMBackend::BorrowProof LLVMBackend::ProveBorrowedSlot(const llvm::AllocaInst* slot,
        const llvm::Instruction* before, int depth)
{
        const BorrowProof unproven;
        if (slot == nullptr || before == nullptr || depth > 8 || !slot->getAllocatedType()->isPointerTy())
            return unproven;
        // '&b' taken or captured by reference: something else may rewrite it.
        for (const llvm::User* user : slot->users())
        {
            if (llvm::isa<llvm::LoadInst>(user)) continue;
            const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getValueOperand() == slot) return unproven;
        }
        BorrowProof result;
        size_t visited = 0;
        std::unordered_set<const llvm::Value*> storedSlots;
        std::unordered_set<const llvm::BasicBlock*> seen;
        // {block, first instruction NOT to scan}; a null stop scans the whole block.
        std::vector<std::pair<const llvm::BasicBlock*, const llvm::Instruction*>> work{
            { before->getParent(), before } };
        while (!work.empty())
        {
            auto [block, stop] = work.back();
            work.pop_back();
            auto it = stop != nullptr ? stop->getIterator() : block->end();
            bool written = false;
            while (!written && it != block->begin())
            {
                const llvm::Instruction& inst = *--it;
                borrowBudgetUsed_++;
                if (++visited > kBorrowWalkBudget) return unproven;
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                if (store == nullptr || store->getPointerOperand() != slot)
                {
                    if (MayDisturbBorrowOwner(inst, storedSlots)) return unproven;
                    continue;
                }
                const llvm::Value* stored = store->getValueOperand();
                BorrowProof write = ProveBorrow(stored, true, depth + 1, true);
                // The value was made earlier: `move u` or a destructor can sit between it and the write.
                if (!write.Proven || !BorrowStillHeld(write, stored, store, slot)) return unproven;
                if (!result.Proven || result.Callee.empty()) result.Callee = write.Callee;
                result.Proven = true;
                result.OwnerRoots.append(write.OwnerRoots.begin(), write.OwnerRoots.end());
                written = true;
            }
            if (written) continue;
            if (block->isEntryBlock()) return unproven;
            for (const llvm::BasicBlock* pred : llvm::predecessors(block))
                if (seen.insert(pred).second) work.push_back({ pred, nullptr });
        }
        for (const llvm::Value* root : result.OwnerRoots)
            if (storedSlots.contains(root)) return unproven;
        return result;
}

bool LLVMBackend::FunctionReturnsProvenBorrow(const llvm::Function* fn, int depth)
{
        if (depth > 4 || !FunctionBodyIsComplete(fn) || !fn->getReturnType()->isPointerTy()) return false;
        bool sawBorrow = false;
        for (const llvm::BasicBlock& block : *fn)
        {
            const auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(block.getTerminator());
            if (ret == nullptr) continue;
            const llvm::Value* value = ret->getReturnValue();
            if (value == nullptr || llvm::isa<llvm::ConstantPointerNull>(value)) continue;
            // A local's destructor runs after the returned value is read.
            const BorrowProof returned = ProveBorrow(value, true, depth + 2, true);
            if (!returned.Proven || !BorrowStillHeld(returned, value, ret)) return false;
            sawBorrow = true;
        }
        return sawBorrow;
}

// A raw local holding the passed value, or null for a value written directly in the argument.
static const llvm::AllocaInst* BorrowSinkLocal(const llvm::Value* value)
{
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        const auto* slot = load != nullptr
            ? llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand()) : nullptr;
        return slot != nullptr && !slot->hasMetadata("cflat.join-temp") ? slot : nullptr;
}

// The call the passed value goes into; null when it is not emitted (or is inlined).
static const llvm::CallBase* BorrowConsumingCall(const llvm::Value* value)
{
        std::vector<const llvm::Value*> work{ value };
        for (size_t i = 0; i < work.size() && i < 32; i++)
            for (const llvm::User* user : work[i]->users())
            {
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                    call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call))
                    return call;
                if (llvm::isa<llvm::CastInst>(user) || llvm::isa<llvm::InsertValueInst>(user))
                    work.push_back(user);
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    store != nullptr && store->getValueOperand() == work[i]
                    && llvm::isa<llvm::AllocaInst>(store->getPointerOperand()))
                    for (const llvm::User* reader : store->getPointerOperand()->users())
                        if (llvm::isa<llvm::LoadInst>(reader)) work.push_back(reader);
            }
        return nullptr;
}

// A value borrowed at a move sink is decided once its call is emitted: later arguments run first.
void LLVMBackend::RecordBorrowSink(const std::string& functionName, const std::string& paramName,
        const llvm::Value* value)
{
        const auto* passed = llvm::dyn_cast_or_null<llvm::Instruction>(value);
        if (passed == nullptr || !passed->getType()->isPointerTy() || !IsInsertBlockLive()) return;
        const llvm::AllocaInst* local = BorrowSinkLocal(passed);
        std::string name;
        if (local != nullptr)
            name = FindVariableNameByStorage(const_cast<llvm::AllocaInst*>(local));
        // Decided after a loop closed its scopes: prove once now, which tags the named owners.
        if (!BorrowBudgetSpent(passed->getFunction()) && std::ranges::any_of(openDeferredLoops_,
                [&](const auto& open) { return open.first == passed->getFunction(); }))
        {
            if (local != nullptr)
                ProveBorrowedSlot(local, passed);
            else
                ProveBorrow(passed, false, 0, false);
        }
        pendingProvenBorrowSinks_.push_back({ llvm::WeakVH(const_cast<llvm::Instruction*>(passed)),
            paramName, functionName, name, sourceFileName, currentLine, currentColumn, borrowSinkCount_++ });
}

void LLVMBackend::DropBorrowSinksSince(size_t mark)
{
        const auto since = [&](const ProvenBorrowSink& sink) { return sink.Order >= mark; };
        std::erase_if(pendingProvenBorrowSinks_, since);
        std::erase_if(loopBorrowSinks_, since);
}

// Sinks outside an open loop are decided; the rest are held until it closes. At the end of an
// expect_error scope inside a loop, those settled within their own block are decided too.
void LLVMBackend::ResolveProvenBorrowSinks(bool atExpectBlockEnd)
{
        if (atExpectBlockEnd)
        {
            std::ranges::move(loopBorrowSinks_, std::back_inserter(pendingProvenBorrowSinks_));
            loopBorrowSinks_.clear();
        }
        if (pendingProvenBorrowSinks_.empty()) return;
        std::vector<ProvenBorrowSink> ready, waiting;
        for (ProvenBorrowSink& sink : pendingProvenBorrowSinks_)
        {
            const auto* passed = llvm::dyn_cast_or_null<llvm::Instruction>(
                static_cast<llvm::Value*>(sink.Value));
            if (passed == nullptr || passed->getParent() == nullptr) continue;
            const bool looping = std::ranges::any_of(openDeferredLoops_,
                [&](const auto& open) { return open.first == passed->getFunction(); });
            if (looping && !atExpectBlockEnd)
            {
                loopBorrowSinks_.push_back(std::move(sink));
                continue;
            }
            // No call yet: a generic body is being instantiated while this call is still lowered.
            const bool lowered = BorrowConsumingCall(passed) != nullptr;
            bool decide = lowered && !looping;
            if (lowered && looping)
            {
                const llvm::AllocaInst* local = BorrowSinkLocal(passed);
                decide = local == nullptr || std::ranges::any_of(local->users(), [&](const llvm::User* user) {
                    const auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                    return store != nullptr && store->getParent() == passed->getParent()
                        && IsAboveInBlock(store, passed);
                });
            }
            (decide ? ready : waiting).push_back(std::move(sink));
        }
        pendingProvenBorrowSinks_ = std::move(waiting);
        std::ranges::sort(ready, {}, &ProvenBorrowSink::Order);
        for (const ProvenBorrowSink& sink : ready)
        {
            const auto* passed = llvm::cast<llvm::Instruction>(static_cast<llvm::Value*>(sink.Value));
            if (BorrowBudgetSpent(passed->getFunction())) continue;
            const llvm::CallBase* call = BorrowConsumingCall(passed);
            const llvm::AllocaInst* local = BorrowSinkLocal(passed);
            const BorrowProof proof = local != nullptr ? ProveBorrowedSlot(local, passed)
                : ProveBorrow(passed, false, 0, false);
            if (!proof.Proven || !BorrowStillHeld(proof, passed, call)) continue;
            ReportingFileScope report(this, sink.File, sink.Line, sink.Column);
            if (local != nullptr)
                ReportProvenBorrowedLocal(proof, sink.Name, sink.Parameter, sink.Function);
            else
                LogBorrowedPointerMoveSinkError(proof.Callee.empty() ? std::string("a borrowed pointer")
                        : std::format("the borrowed result of '{}'", proof.Callee),
                    sink.Parameter, sink.Function, "", false);
            return;
        }
}

void LLVMBackend::ReportProvenBorrowedLocal(const BorrowProof& proof, const std::string& name,
        const std::string& paramName, const std::string& functionName)
{
        if (!proof.Callee.empty())
        {
            LogBorrowedPointerMoveSinkError(std::format("the borrowed result of '{}'", proof.Callee),
                paramName, functionName, "", false);
            return;
        }
        for (const llvm::Value* root : proof.OwnerRoots)
        {
            const std::string owner = FindVariableNameByStorage(const_cast<llvm::Value*>(root));
            const NamedVariable* binding = FindVariableByStorage(root);
            if (!owner.empty() && binding != nullptr && binding->TypeAndValue.IsUnique)
            {
                LogOwningLocalCopyMoveSinkError(name, owner, paramName, functionName, root);
                return;
            }
        }
        LogBorrowedPointerMoveSinkError(std::format("borrowed pointer '{}'", name), paramName,
            functionName, "", false);
}

bool LLVMBackend::RejectMoveParamFromBorrowedPointerValue(const std::string& functionName,
        const std::string& paramName, const NamedVariable& arg, llvm::Value* value)
{
        if (value == nullptr) return false;
        // A raw local is judged by DiagnoseBorrowedMoveSinkArg; a direct value waits for its call.
        const auto proveLater = [&] {
            const auto* passed = llvm::dyn_cast<llvm::Instruction>(value);
            if (passed != nullptr && BorrowSinkLocal(passed) == nullptr)
                RecordBorrowSink(functionName, paramName, value);
            return false;
        };
        // A '??' join can reach a move sink without the pointer flag set.
        if (!arg.TypeAndValue.Pointer) return proveLater();
        std::string source;
        // An interior pointer is never an owning slot: any GEP is refused, zero offset included (`q + 0`,
        // `&p->first`), since the owning slot stays live and the sink frees it a second time.
        if (llvm::isa<llvm::GEPOperator>(value))
            source = "pointer arithmetic";
        // A plain-pointer call result is a borrow unless the callee infers it owned (`return new`/owned local).
        const bool ownedTemp = IsOwnedNewTemp(value) || IsOwningPtrTempValue(value)
            || IsMovedOutPtrValue(value);
        if (source.empty() && !ownedTemp)
            if (auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            {
                const llvm::Function* fn = call->getCalledFunction();
                if (fn == nullptr)
                {
                    // Indirect call: the closure's declared return decides (no inference for values).
                    if (!arg.TypeAndValue.IsMove)
                        source = "the borrowed result of a function value";
                }
                // A unique<T> accessor's own result is proven like any borrow, after its call.
                else if (std::string name = BorrowedCallResultName(call);
                         !name.empty() && !IsCoreUniqueRawGetter(FindSymbolForFunction(fn)))
                    source = std::format("the borrowed result of '{}'", name);
            }
        // A C macro wrapper whose pointer arguments include a borrow (`CM(1, &x)`, `CM(new T, s)`).
        if (source.empty())
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
            {
                auto* wrapper = llvm::dyn_cast<llvm::CallBase>(load->getPointerOperand());
                if (wrapper != nullptr && wrapper->getCalledFunction() != nullptr
                    && wrapper->getCalledFunction()->getName().starts_with("__cflat_free_")
                    && wrapper->getMetadata("cflat.cmacro.pointer.borrowed") != nullptr)
                    source = "the borrowed result of a C macro";
            }
        // Proof last, so a shape refused above keeps its wording.
        if (source.empty()) return proveLater();
        LogBorrowedPointerMoveSinkError(source, paramName, functionName, "", false);
        return true;
}

llvm::Value* LLVMBackend::CreateOperation(const std::string& oper, llvm::Value* left, llvm::Value* right)
{
        if (left == nullptr)
            return right;

        Operation op = ParseOperation(oper);

        return CreateOperation(op, left, right);
    }

bool LLVMBackend::CheckUndefinedConstantIntegerOperation(Operation op,
    const llvm::APInt& leftValue, unsigned leftBits, bool leftIsUnsigned,
    const llvm::APInt& rightValue, unsigned rightBits, bool rightIsUnsigned,
    bool reportError) const
{
    const bool isDivision = op == Operation::Divide || op == Operation::DivideAssignment;
    const bool isModulo = op == Operation::Modulo || op == Operation::ModAssignment;
    const bool isLeftShift = op == Operation::ShiftLeft || op == Operation::LeftShiftAssignment;
    const bool isRightShift = op == Operation::ShiftRight || op == Operation::RightShiftAssignment;
    if (!isDivision && !isModulo && !isLeftShift && !isRightShift)
        return false;

    const auto operationName = [&]() -> const char* {
        if (op == Operation::DivideAssignment) return "/=";
        if (op == Operation::ModAssignment) return "%=";
        if (op == Operation::LeftShiftAssignment) return "<<=";
        if (op == Operation::RightShiftAssignment) return ">>=";
        if (isDivision) return "/";
        if (isModulo) return "%";
        return isLeftShift ? "<<" : ">>";
    };
    const auto extend = [](const llvm::APInt& value, unsigned sourceBits, bool isUnsigned,
                           unsigned targetBits) {
        llvm::APInt normalized = isUnsigned ? value.zextOrTrunc(sourceBits)
                                             : value.sextOrTrunc(sourceBits);
        return isUnsigned ? normalized.zextOrTrunc(targetBits)
                          : normalized.sextOrTrunc(targetBits);
    };

    if (isLeftShift || isRightShift)
    {
        if (leftBits == 0 || rightBits == 0) return false;
        const llvm::APInt left = extend(leftValue, leftBits, leftIsUnsigned, leftBits);
        const llvm::APInt right = extend(rightValue, rightBits, rightIsUnsigned, rightBits);
        const bool negative = !rightIsUnsigned && right.isNegative();
        const bool tooLarge = !negative && right.getLimitedValue() >= leftBits;
        if (!negative && !tooLarge) return false;

        const std::string leftText = llvm::toString(left, 10, !leftIsUnsigned);
        const std::string rightText = llvm::toString(right, 10, !rightIsUnsigned);
        std::string fix;
        if (negative)
            fix = "use a nonnegative shift count";
        else if (leftBits <= 32)
            fix = std::format("use a wider left operand, e.g. '(i64)1 {} {}' or '1L {} {}'",
                              isLeftShift ? "<<" : ">>", rightText,
                              isLeftShift ? "<<" : ">>", rightText);
        else if (leftBits <= 64)
            fix = std::format("use a wider left operand, e.g. '(i128)1 {} {}'",
                              isLeftShift ? "<<" : ">>", rightText);
        else
            fix = std::format("reduce the shift count below {}", leftBits);
        if (reportError)
            LogError(std::format("constant integer operation '{}' is undefined for folded values {} and {}: "
                                 "{} (shift count must be in [0, {}))",
                                 operationName(), leftText, rightText, fix, leftBits));
        return true;
    }

    if (leftBits == 0 || rightBits == 0) return false;
    const unsigned commonBits = std::max(leftBits, rightBits);
    const bool commonUnsigned = leftIsUnsigned == rightIsUnsigned
        ? leftIsUnsigned
        : leftIsUnsigned ? leftBits >= rightBits : rightBits >= leftBits;
    const llvm::APInt left = extend(leftValue, leftBits, leftIsUnsigned, commonBits);
    const llvm::APInt right = extend(rightValue, rightBits, rightIsUnsigned, commonBits);
    if (right.isZero())
    {
        if (reportError)
            LogError(std::format("constant integer operation '{}' is undefined for folded values {} and {}: "
                                 "division by zero",
                                 operationName(), llvm::toString(left, 10, !commonUnsigned),
                                 llvm::toString(right, 10, !commonUnsigned)));
        return true;
    }
    if (!commonUnsigned && left.isMinSignedValue() && right.isAllOnes())
    {
        if (reportError)
            LogError(std::format("constant integer operation '{}' is undefined for folded values {} and {}: "
                                 "signed minimum divided by -1 overflows",
                                 operationName(), llvm::toString(left, 10, true),
                                 llvm::toString(right, 10, true)));
        return true;
    }
    return false;
}

bool LLVMBackend::IsLiteralOperandText(const std::string& text)
{
    if (text.empty()) return false;
    for (const char c : text)
        if (std::string_view("0123456789()+-*/% \t").find(c) == std::string_view::npos) return false;
    return true;
}

bool LLVMBackend::DeadDivisionExempt(Operation op) const
{
    const bool division = op == Operation::Divide || op == Operation::DivideAssignment
        || op == Operation::Modulo || op == Operation::ModAssignment;
    return division && !pureLiteralDivide_ && (IsConstantDeadPosition() || typeDependentDivide_);
}

bool LLVMBackend::RejectConstantZeroDivisor(Operation op, llvm::Value* left, llvm::Value* right) const
{
    if (op != Operation::Divide && op != Operation::DivideAssignment
        && op != Operation::Modulo && op != Operation::ModAssignment)
        return false;
    if (!literalDivisor_ || left == nullptr || right == nullptr || !left->getType()->isIntegerTy()
        || genericValueBindings_ != 0 || unevaluatedCodegenDepth_ != 0 || DeadDivisionExempt(op))
        return false;
    auto* divisor = llvm::dyn_cast<llvm::ConstantInt>(right);
    if (divisor == nullptr || !divisor->isZero()) return false;
    const char* zeroDivisorOp = op == Operation::Divide ? "/"
        : op == Operation::DivideAssignment ? "/=" : op == Operation::Modulo ? "%" : "%=";
    LogError(std::format("constant integer operation '{}' is undefined for a zero divisor: "
                         "division by zero", zeroDivisorOp));
    return true;
}

llvm::Value* LLVMBackend::CreateOperation(Operation op, llvm::Value* left, llvm::Value* right, bool intIsUnsigned)
{
        if (left == nullptr)
            return right;

        RejectBareFunctionValue(left);
        RejectBareFunctionValue(right);

        // An integer compared with a string literal: the literal is text, not an address. Same header
        // as the overload refusal that '"5" == x' gets, so both orders read alike.
        if (left->getType()->isPointerTy() != right->getType()->isPointerTy())
        {
            llvm::Value* literalSide = left->getType()->isPointerTy() ? left : right;
            llvm::Value* intSide = literalSide == left ? right : left;
            const char* comparison = nullptr;
            switch (op)
            {
            case Operation::Equal: comparison = "operator=="; break;
            case Operation::NotEqual: comparison = "operator!="; break;
            case Operation::Less: comparison = "operator<"; break;
            case Operation::LessEqual: comparison = "operator<="; break;
            case Operation::Greater: comparison = "operator>"; break;
            case Operation::GreaterEqual: comparison = "operator>="; break;
            default: break;
            }
            // A float side has no string comparison either: without this it reached FCmp with a pointer.
            if (comparison != nullptr
                && (intSide->getType()->isIntegerTy() || intSide->getType()->isFloatingPointTy())
                && IsStringLiteralConstant(llvm::dyn_cast_or_null<llvm::Constant>(literalSide)))
            {
                const std::string intName = intSide->getType()->isIntegerTy(8) ? std::string("char")
                    : LlvmTypeToTypeName(intSide->getType());
                const std::string first = literalSide == left ? "string" : intName;
                const std::string second = literalSide == left ? intName : "string";
                LogError(std::format("no overload of '{}' matches the given arguments.\n"
                    "  Call arguments (2):\n    [0] {} <unnamed>\n    [1] {} <unnamed>",
                    comparison, first, second));
                return nullptr;
            }
        }

        // Pointer operations: must run before Upconvert, which would corrupt pointer/int pairs.
        if (left->getType()->isPointerTy() || right->getType()->isPointerTy())
        {
            auto* i64Ty = builder->getInt64Ty();
            bool leftIsPtr  = left->getType()->isPointerTy();
            bool rightIsPtr = right->getType()->isPointerTy();
            const bool hasInvalidPointerOperator = [&]() {
                switch (op)
                {
                case Operation::Multiply:
                case Operation::MultiplyAssignment:
                case Operation::Divide:
                case Operation::DivideAssignment:
                case Operation::Modulo:
                case Operation::ModAssignment:
                case Operation::ShiftLeft:
                case Operation::LeftShiftAssignment:
                case Operation::ShiftRight:
                case Operation::RightShiftAssignment:
                case Operation::BitwiseAnd:
                case Operation::AndAssignment:
                case Operation::BitwiseOr:
                case Operation::OrAssignment:
                case Operation::BitwiseXor:
                case Operation::XorAssignment:
                    return true;
                case Operation::Add:
                case Operation::AddAssignment:
                {
                    const bool leftIndexType = !leftIsPtr && left->getType()->isStructTy();
                    const bool rightIndexType = !rightIsPtr && right->getType()->isStructTy();
                    const bool keepExistingIndexDiagnostic = leftIndexType || rightIndexType
                        || (!leftIsPtr && LlvmTypeToTypeName(left->getType()) == "string")
                        || (!rightIsPtr && LlvmTypeToTypeName(right->getType()) == "string");
                    return (leftIsPtr && rightIsPtr)
                        || (!keepExistingIndexDiagnostic
                            && leftIsPtr && !rightIsPtr && !right->getType()->isIntegerTy())
                        || (!keepExistingIndexDiagnostic
                            && rightIsPtr && !leftIsPtr && !left->getType()->isIntegerTy());
                }
                case Operation::Subtract:
                case Operation::MinusAssignment:
                    return !(leftIsPtr && rightIsPtr)
                        && ((leftIsPtr && !right->getType()->isIntegerTy())
                            || (rightIsPtr && !left->getType()->isIntegerTy()));
                default:
                    return false;
                }
            }();
            if (hasInvalidPointerOperator)
            {
                const char* opText = "operator";
                switch (op)
                {
                case Operation::Multiply: case Operation::MultiplyAssignment: opText = "*"; break;
                case Operation::Divide: case Operation::DivideAssignment: opText = "/"; break;
                case Operation::Modulo: case Operation::ModAssignment: opText = "%"; break;
                case Operation::ShiftLeft: case Operation::LeftShiftAssignment: opText = "<<"; break;
                case Operation::ShiftRight: case Operation::RightShiftAssignment: opText = ">>"; break;
                case Operation::BitwiseAnd: case Operation::AndAssignment: opText = "&"; break;
                case Operation::BitwiseOr: case Operation::OrAssignment: opText = "|"; break;
                case Operation::BitwiseXor: case Operation::XorAssignment: opText = "^"; break;
                case Operation::Add: case Operation::AddAssignment: opText = "+"; break;
                case Operation::Subtract: case Operation::MinusAssignment: opText = "-"; break;
                default: break;
                }
                const auto operandTypeName = [&](llvm::Type* type) {
                    return type->isPointerTy() ? std::string("pointer")
                                               : LlvmTypeToTypeName(type);
                };
                // A pointer is not a number: only '+=' / '-=' with an integer step reach a pointer.
                const bool numericCompound = op == Operation::MultiplyAssignment
                    || op == Operation::DivideAssignment || op == Operation::ModAssignment
                    || op == Operation::LeftShiftAssignment || op == Operation::RightShiftAssignment
                    || op == Operation::AndAssignment || op == Operation::OrAssignment
                    || op == Operation::XorAssignment;
                if (numericCompound)
                {
                    LogError(std::format(
                        "a pointer is not a number - '{}=' does not apply to a pointer; "
                        "only '+=' / '-=' with an integer step do", opText));
                    return nullptr;
                }
                LogError(std::format(
                    "cannot apply binary operator '{}' to operands of type '{}' and '{}': "
                    "pointer arithmetic is limited to pointer +/- integer, pointer - pointer, "
                    "and comparisons",
                    opText, operandTypeName(left->getType()), operandTypeName(right->getType())));
                return nullptr;
            }
            switch (op)
            {
            case Operation::Less:
            case Operation::Greater:
            case Operation::LessEqual:
            case Operation::GreaterEqual:
            {
                // Address comparison: convert both sides to i64 and compare as unsigned integers.
                if (leftIsPtr)  left  = builder->CreatePtrToInt(left,  i64Ty);
                else if (!left->getType()->isIntegerTy(64))  left  = builder->CreateSExt(left,  i64Ty);
                if (rightIsPtr) right = builder->CreatePtrToInt(right, i64Ty);
                else if (!right->getType()->isIntegerTy(64)) right = builder->CreateSExt(right, i64Ty);
                auto pred = op == Operation::Less      ? llvm::ICmpInst::ICMP_ULT :
                            op == Operation::Greater   ? llvm::ICmpInst::ICMP_UGT :
                            op == Operation::LessEqual ? llvm::ICmpInst::ICMP_ULE :
                                                         llvm::ICmpInst::ICMP_UGE;
                return builder->CreateICmp(pred, left, right);
            }
            case Operation::BitwiseAnd:
            case Operation::AndAssignment:
            case Operation::BitwiseOr:
            case Operation::OrAssignment:
            case Operation::BitwiseXor:
            case Operation::XorAssignment:
            {
                // Bitwise masking: ptrtoint, op, inttoptr.  Result type matches the pointer side.
                auto* ptrTy = leftIsPtr ? left->getType() : right->getType();
                if (leftIsPtr)  left  = builder->CreatePtrToInt(left,  i64Ty);
                else if (!left->getType()->isIntegerTy(64))  left  = builder->CreateZExtOrTrunc(left,  i64Ty);
                if (rightIsPtr) right = builder->CreatePtrToInt(right, i64Ty);
                else if (!right->getType()->isIntegerTy(64)) right = builder->CreateZExtOrTrunc(right, i64Ty);
                llvm::Value* res;
                switch (op)
                {
                case Operation::BitwiseAnd: case Operation::AndAssignment: res = builder->CreateAnd(left, right); break;
                case Operation::BitwiseOr:  case Operation::OrAssignment:  res = builder->CreateOr(left,  right); break;
                default:                                                    res = builder->CreateXor(left, right); break;
                }
                return builder->CreateIntToPtr(res, ptrTy);
            }
            case Operation::Add:
            case Operation::AddAssignment:
            case Operation::Subtract:
            case Operation::MinusAssignment:
            {
                if (leftIsPtr && rightIsPtr)
                {
                    // ptr - ptr: byte difference as i64.
                    left  = builder->CreatePtrToInt(left,  i64Ty);
                    right = builder->CreatePtrToInt(right, i64Ty);
                    return builder->CreateSub(left, right, "ptrdiff");
                }
                // ptr +/- int (no element-type context here): byte arithmetic via i8 GEP.
                auto* ptrVal = leftIsPtr  ? left  : right;
                auto* intVal = leftIsPtr  ? right : left;
                if (!intVal->getType()->isIntegerTy())
                {
                    const std::string indexType = LlvmTypeToTypeName(intVal->getType());
                    if ((op == Operation::Add || op == Operation::AddAssignment)
                        && indexType == "string")
                        LogError("cannot add a value of type '" + indexType
                                 + "' to a pointer; convert the pointer to a string first, e.g. \"\" + ptr");
                    else
                        LogError("cannot use a value of type '" + indexType
                                 + "' as a pointer arithmetic index; the index must be an integer");
                }
                // Widen by signedness first, then negate: `p - u8` negates at 64 bits.
                intVal = Upconvert(intVal, i64Ty, intIsUnsigned);
                if ((op == Operation::Subtract || op == Operation::MinusAssignment) && leftIsPtr)
                    intVal = builder->CreateNeg(intVal, "neg");
                return builder->CreateGEP(builder->getInt8Ty(), ptrVal, intVal, "ptrarith");
            }
            case Operation::Equal:
            case Operation::NotEqual:
                // Backstop: ptr vs a plain struct value can never form a valid icmp. Without this
                // the integer path below emits mismatched operands and fails module verification.
                // Fat-ptr structs are excluded - they legitimately compare by extracted field.
                if (IsPlainStructOperand(left) || IsPlainStructOperand(right))
                    LogError("cannot compare a pointer with a struct value - declare an 'operator==' whose first "
                             "parameter is the pointer type, or dereference the pointer");
                break;
            default:
                break;  // logical ops, etc. fall through to the integer path below
            }
        }

        // simd<T,N> operands: element-wise vector ops. A <N x float> answers false to the scalar
        // isFloatingPointTy() check below, so vectors must be handled before the scalar paths.
        if (left->getType()->isVectorTy() || right->getType()->isVectorTy())
            return CreateVectorOperation(op, left, right);

        // C integer promotion, scoped to the compile-time fold case (both operands
        // are constants). Widening sub-int constants to i32 stops expressions over
        // small literals (e.g. 1 << 20, 4 * 1024 * 1024) from overflowing in the
        // literals' minimal storage width. Runtime narrow arithmetic is left alone
        // so its result keeps the narrow type and still matches narrow return/storage.
        if (llvm::isa<llvm::ConstantInt>(left) && llvm::isa<llvm::ConstantInt>(right))
        {
            left = PromoteToInt(left);
            right = PromoteToInt(right);
        }

        const unsigned operationLeftBits = left->getType()->isIntegerTy()
            ? left->getType()->getIntegerBitWidth() : 0;
        const unsigned operationRightBits = right->getType()->isIntegerTy()
            ? right->getType()->getIntegerBitWidth() : 0;
        if (auto* leftConstant = llvm::dyn_cast<llvm::ConstantInt>(left))
            if (auto* rightConstant = llvm::dyn_cast<llvm::ConstantInt>(right))
                if (!DeadDivisionExempt(op) && CheckUndefinedConstantIntegerOperation(op,
                        leftConstant->getValue(), operationLeftBits, false, rightConstant->getValue(),
                        operationRightBits, false))
                    return nullptr;
        if (RejectConstantZeroDivisor(op, left, right))
            return nullptr;

        // Upconvert both
        left = Upconvert(left, right);
        right = Upconvert(right, left);

        // Note: NSW (No Signed Wrap) and NUS(No Unsigned Wrap)
        const char* integerOnlyOperator = nullptr;
        switch (op)
        {
        case Operation::Modulo:
        case Operation::ModAssignment: integerOnlyOperator = "%"; break;
        case Operation::BitwiseAnd:
        case Operation::AndAssignment: integerOnlyOperator = "&"; break;
        case Operation::BitwiseOr:
        case Operation::OrAssignment: integerOnlyOperator = "|"; break;
        case Operation::BitwiseXor:
        case Operation::XorAssignment: integerOnlyOperator = "^"; break;
        case Operation::ShiftLeft:
        case Operation::LeftShiftAssignment: integerOnlyOperator = "<<"; break;
        case Operation::ShiftRight:
        case Operation::RightShiftAssignment: integerOnlyOperator = ">>"; break;
        default: break;
        }
        if (integerOnlyOperator != nullptr
            && (left->getType()->isFloatingPointTy() || right->getType()->isFloatingPointTy()))
        {
            LogError(std::format("operator '{}' requires integer operands", integerOnlyOperator));
            return nullptr;
        }
        if (left->getType()->isFloatingPointTy() || right->getType()->isFloatingPointTy())
        {
            switch (op)
            {
            case Operation::AddAssignment:
            case Operation::Add:
            {
                return builder->CreateFAdd(left, right);
            }
            case Operation::MinusAssignment:
            case Operation::Subtract:
            {
                return builder->CreateFSub(left, right);
            }
            case Operation::MultiplyAssignment:
            case Operation::Multiply:
            {
                return builder->CreateFMul(left, right);
            }
            case Operation::DivideAssignment:
            case Operation::Divide:
            {
                return builder->CreateFDiv(left, right);
            }
            case Operation::ModAssignment:
            case Operation::Modulo:
            {
                return builder->CreateFRem(left, right);
            }
            case Operation::Equal:
            {
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_OEQ, left, right);
            }
            case Operation::NotEqual:
            {
                // Unordered: any NaN operand is unequal, so 'x != x' detects NaN as in C.
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_UNE, left, right);
            }
            case Operation::Greater:
            {
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_OGT, left, right);
            }
            case Operation::GreaterEqual:
            {
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_OGE, left, right);
            }
            case Operation::Less:
            {
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_OLT, left, right);
            }
            case Operation::LessEqual:
            {
                return builder->CreateFCmp(llvm::ICmpInst::FCMP_OLE, left, right);
            }
            }
        }
        else
        {
            switch (op)
            {
            case Operation::AddAssignment:
            case Operation::Add:
            {
                return builder->CreateAdd(left, right);
            }
            case Operation::MinusAssignment:
            case Operation::Subtract:
            {
                return builder->CreateSub(left, right);
            }
            case Operation::MultiplyAssignment:
            case Operation::Multiply:
            {
                return builder->CreateMul(left, right);
            }
            case Operation::DivideAssignment:
            case Operation::Divide:
            {
                return builder->CreateSDiv(left, right);
            }
            case Operation::ModAssignment:
            case Operation::Modulo:
            {
                return builder->CreateSRem(left, right);
            }
            case Operation::Equal:
            {
                // Fat-ptr compared to nullptr: ICmp on a distinguishing field.
                // Closure fat ptr: compare fnptr (field 0); interface fat ptr: data ptr (field 1).
                if (left->getType() != right->getType() && left->getType()->isStructTy())
                {
                    auto* st = llvm::cast<llvm::StructType>(left->getType());
                    unsigned field = (st->getName() == "__closure_fat_ptr") ? 0u : 1u;
                    left  = builder->CreateExtractValue(left, {field});
                    right = llvm::Constant::getNullValue(left->getType());
                }
                return builder->CreateICmp(llvm::ICmpInst::ICMP_EQ, left, right);
            }
            case Operation::NotEqual:
            {
                if (left->getType() != right->getType() && left->getType()->isStructTy())
                {
                    auto* st = llvm::cast<llvm::StructType>(left->getType());
                    unsigned field = (st->getName() == "__closure_fat_ptr") ? 0u : 1u;
                    left  = builder->CreateExtractValue(left, {field});
                    right = llvm::Constant::getNullValue(left->getType());
                }
                return builder->CreateICmp(llvm::ICmpInst::ICMP_NE, left, right);
            }
            case Operation::Greater:
            {
                return builder->CreateICmp(llvm::ICmpInst::ICMP_SGT, left, right);
            }
            case Operation::GreaterEqual:
            {
                return builder->CreateICmp(llvm::ICmpInst::ICMP_SGE, left, right);
            }
            case Operation::Less:
            {
                return builder->CreateICmp(llvm::ICmpInst::ICMP_SLT, left, right);
            }
            case Operation::LessEqual:
            {
                return builder->CreateICmp(llvm::ICmpInst::ICMP_SLE, left, right);
            }
            case Operation::LogicalAnd:
            {
                // Normalize to i1 so AND behaves logically. isdigit() returns 4/8, which
                // would AND to 0 against an i1-widened left side (1 & 4 == 0).
                if (!left->getType()->isIntegerTy(1))
                    left = builder->CreateICmpNE(left, llvm::Constant::getNullValue(left->getType()), "tobool");
                if (!right->getType()->isIntegerTy(1))
                    right = builder->CreateICmpNE(right, llvm::Constant::getNullValue(right->getType()), "tobool");
                return builder->CreateAnd(left, right);
            }
            case Operation::BitwiseAnd:
            case Operation::AndAssignment:
            {
                return builder->CreateAnd(left, right);
            }
            case Operation::LogicalOr:
            {
                if (!left->getType()->isIntegerTy(1))
                    left = builder->CreateICmpNE(left, llvm::Constant::getNullValue(left->getType()), "tobool");
                if (!right->getType()->isIntegerTy(1))
                    right = builder->CreateICmpNE(right, llvm::Constant::getNullValue(right->getType()), "tobool");
                return builder->CreateOr(left, right);
            }
            case Operation::BitwiseOr:
            case Operation::OrAssignment:
            {
                return builder->CreateOr(left, right);
            }
            case Operation::BitwiseXor:
            case Operation::XorAssignment:
                return builder->CreateXor(left, right);
            case Operation::ShiftLeft:
            case Operation::LeftShiftAssignment:
                return builder->CreateShl(left, right);
            case Operation::ShiftRight:
            case Operation::RightShiftAssignment:
                return builder->CreateAShr(left, right);
            }
        }

        LogError(std::format("unhandled operation {}", static_cast<int>(op)));
        return right;
    }

llvm::Value* LLVMBackend::CreateOperation(Operation op, llvm::Value* left, llvm::Value* right,
                                  bool leftIsUnsigned, bool rightIsUnsigned)
{
        if (left == nullptr)
            return right;

        // Delegate pointer operations before Upconvert can corrupt pointer/int pairs.
        if (left->getType()->isPointerTy() || right->getType()->isPointerTy())
            return CreateOperation(op, left, right, left->getType()->isPointerTy() ? rightIsUnsigned : leftIsUnsigned);

        // simd<T,N> operands: element-wise ops. A <N x iX>/<N x float> answers false to the scalar
        // isFloatingPointTy() check below, so vectors must be handled before the integer switch.
        if (left->getType()->isVectorTy() || right->getType()->isVectorTy())
            return CreateVectorOperation(op, left, right, leftIsUnsigned, rightIsUnsigned);

        // C integer promotion: a bool (i1) or i8/i16/u8/u16 operand becomes a SIGNED i32 (bool and
        // unsigned zero-extend) before the usual arithmetic conversions, so `(i8)-1 < (u8)3` compares
        // signed and `s + s` is int. The result keeps the promoted width; narrowing is the store's job.
        unsigned preLeftBits  = left->getType()->isIntegerTy()  ? left->getType()->getIntegerBitWidth()  : 0;
        unsigned preRightBits = right->getType()->isIntegerTy() ? right->getType()->getIntegerBitWidth() : 0;
        bool leftNarrow  = (preLeftBits == 1 || preLeftBits == 8 || preLeftBits == 16);
        bool rightNarrow = (preRightBits == 1 || preRightBits == 8 || preRightBits == 16);
        if (leftNarrow)
        {
            left = Upconvert(left, builder->getInt32Ty(), leftIsUnsigned);
            leftIsUnsigned = false;
        }
        if (rightNarrow)
        {
            right = Upconvert(right, builder->getInt32Ty(), rightIsUnsigned);
            rightIsUnsigned = false;
        }

        // C usual arithmetic conversions pick the result signedness from the operand widths:
        // a wider signed type covers the unsigned range, so `(i64)-1 < 1u` stays a signed compare.
        unsigned leftBits  = left->getType()->isIntegerTy()  ? left->getType()->getIntegerBitWidth()  : 0;
        unsigned rightBits = right->getType()->isIntegerTy() ? right->getType()->getIntegerBitWidth() : 0;

        if (auto* leftConstant = llvm::dyn_cast<llvm::ConstantInt>(left))
            if (auto* rightConstant = llvm::dyn_cast<llvm::ConstantInt>(right))
                if (!DeadDivisionExempt(op) && CheckUndefinedConstantIntegerOperation(op,
                        leftConstant->getValue(), leftBits, leftIsUnsigned, rightConstant->getValue(),
                        rightBits, rightIsUnsigned))
                    return nullptr;

        if (RejectConstantZeroDivisor(op, left, right))
            return nullptr;

        left  = Upconvert(left,  right, leftIsUnsigned);
        right = Upconvert(right, left,  rightIsUnsigned);

        bool resultIsUnsigned;
        if (leftIsUnsigned == rightIsUnsigned)
            resultIsUnsigned = leftIsUnsigned;
        else if (leftIsUnsigned)
            resultIsUnsigned = leftBits >= rightBits;
        else
            resultIsUnsigned = rightBits >= leftBits;

        if (left->getType()->isFloatingPointTy() || right->getType()->isFloatingPointTy())
            return CreateOperation(op, left, right);

        auto emitIntegerOp = [&]() -> llvm::Value*
        {
            switch (op)
            {
            case Operation::DivideAssignment:
            case Operation::Divide:
                return resultIsUnsigned ? builder->CreateUDiv(left, right) : builder->CreateSDiv(left, right);
            case Operation::ModAssignment:
            case Operation::Modulo:
                return resultIsUnsigned ? builder->CreateURem(left, right) : builder->CreateSRem(left, right);
            case Operation::Greater:
                return builder->CreateICmp(resultIsUnsigned ? llvm::ICmpInst::ICMP_UGT : llvm::ICmpInst::ICMP_SGT, left, right);
            case Operation::GreaterEqual:
                return builder->CreateICmp(resultIsUnsigned ? llvm::ICmpInst::ICMP_UGE : llvm::ICmpInst::ICMP_SGE, left, right);
            case Operation::Less:
                return builder->CreateICmp(resultIsUnsigned ? llvm::ICmpInst::ICMP_ULT : llvm::ICmpInst::ICMP_SLT, left, right);
            case Operation::LessEqual:
                return builder->CreateICmp(resultIsUnsigned ? llvm::ICmpInst::ICMP_ULE : llvm::ICmpInst::ICMP_SLE, left, right);
            case Operation::ShiftRight:
            case Operation::RightShiftAssignment:
                // Shifts are NOT a usual-arithmetic-conversion op: the result type and signedness
                // come from the LEFT operand alone, so `(i32)-8 >> 1u` stays an arithmetic shift.
                return leftIsUnsigned ? builder->CreateLShr(left, right) : builder->CreateAShr(left, right);
            default:
                return CreateOperation(op, left, right);
            }
        };

        llvm::Value* result = emitIntegerOp();
        // A shift's result is its promoted LEFT operand (C 6.5.7): the count was widened to the common
        // width above, so narrow the result back to the left width (`i << l` is int, not long).
        const bool isShift = op == Operation::ShiftLeft || op == Operation::LeftShiftAssignment
            || op == Operation::ShiftRight || op == Operation::RightShiftAssignment;
        if (isShift && result != nullptr && result->getType()->isIntegerTy()
            && result->getType()->getIntegerBitWidth() > leftBits && leftBits != 0)
            result = builder->CreateTrunc(result, llvm::Type::getIntNTy(*context, leftBits));
        return result;
    }

llvm::Value* LLVMBackend::CreateOperation(const std::string& oper, llvm::Value* left, llvm::Value* right,
                                  bool leftIsUnsigned, bool rightIsUnsigned)
{
        if (left == nullptr)
            return right;
        Operation op = ParseOperation(oper);
        return CreateOperation(op, left, right, leftIsUnsigned, rightIsUnsigned);
    }

llvm::Value* LLVMBackend::CreateNot(llvm::Value* value)
{
        return builder->CreateNot(value);
    }

llvm::Value* LLVMBackend::CreateLogicalNot(llvm::Value* value)
{
        auto* type = value->getType();
        if (type->isIntegerTy(1))
            return builder->CreateNot(value);
        if (type->isPointerTy())
            return builder->CreateIsNull(value);
        if (type->isFloatingPointTy())
            return builder->CreateFCmpOEQ(value, llvm::ConstantFP::get(type, 0.0));
        if (type->isIntegerTy())
            return builder->CreateICmpEQ(value, llvm::ConstantInt::get(type, 0));
        return builder->CreateNot(value);
    }

llvm::Value* LLVMBackend::CreateNeg(llvm::Value* value)
{
        auto* type = value->getType();
        if (type->isFloatingPointTy()
            || (type->isVectorTy()
                && type->getScalarType()->isFloatingPointTy()))
            return builder->CreateFNeg(value);
        return builder->CreateNeg(value);
    }
