#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/Support/SaveAndRestore.h>
#include <limits>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Instructions.h>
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

// ---- Definitions moved out of LLVMBackend.h (WinRT) ----

bool LLVMBackend::IsWinrtClass(const std::string& name) const
{ return winrtClasses.count(name) > 0; }

bool LLVMBackend::ParseUuidToBytes(const std::string& text, uint8_t out[16])
{
        uint8_t textBytes[16] = {};
        int count = 0;
        for (char c : text)
        {
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else continue;
            if (count >= 32) break;
            int bi = count / 2;
            if ((count & 1) == 0) textBytes[bi] = (uint8_t)(v << 4);
            else                  textBytes[bi] = (uint8_t)(textBytes[bi] | v);
            count++;
        }
        if (count < 32) return false;
        // Data1 (u32) and Data2/Data3 (u16) are stored little-endian; Data4 is raw byte order.
        out[0] = textBytes[3]; out[1] = textBytes[2]; out[2] = textBytes[1]; out[3] = textBytes[0];
        out[4] = textBytes[5]; out[5] = textBytes[4];
        out[6] = textBytes[7]; out[7] = textBytes[6];
        for (int i = 8; i < 16; i++) out[i] = textBytes[i];
        return true;
    }

llvm::GlobalVariable* LLVMBackend::EmitIidGlobalFor(const std::string& name)
{
        if (auto it = winrtInstanceIid_.find(name); it != winrtInstanceIid_.end())
            return EmitGuidGlobal(it->second.data());
        uint8_t bytes[16];
        // A header-COM interface is often a typedef alias of its real tag (ID3DBlob -> ID3D10Blob);
        // the uuid annotation lives on the tag, so resolve the alias chain before giving up.
        if (std::string u = FindUuidAnnotationResolving(name); !u.empty() && ParseUuidToBytes(u, bytes))
            return EmitGuidGlobal(bytes);
        for (const auto& i : winrtConsumedModel_.interfaces)
            if (i.fullName == name && !i.iid.empty() && ParseUuidToBytes(i.iid, bytes))
                return EmitGuidGlobal(bytes);
        return nullptr;
    }

llvm::GlobalVariable* LLVMBackend::EmitGuidGlobal(const uint8_t bytes[16])
{
        std::string name = "__winrt_iid_";
        for (int i = 0; i < 16; i++)
        {
            char buf[3];
            snprintf(buf, sizeof(buf), "%02x", bytes[i]);
            name += buf;
        }
        if (auto* existing = module->getNamedGlobal(name)) return existing;

        std::vector<llvm::Constant*> elems;
        elems.reserve(elems.size() + 16);
        for (int i = 0; i < 16; i++) elems.push_back(builder->getInt8(bytes[i]));
        auto* arrTy = llvm::ArrayType::get(builder->getInt8Ty(), 16);
        auto* init = llvm::ConstantArray::get(arrTy, elems);
        return new llvm::GlobalVariable(*module, arrTy, true,
            llvm::GlobalValue::InternalLinkage, init, name);
    }

LLVMBackend::DeclTypeAndValue LLVMBackend::MakeWinrtSlot(const std::string& name, const std::string& retType,
        bool retPtr, std::vector<TypeAndValue::FuncPtrParam> params)
{
        DeclTypeAndValue f;
        f.VariableName = name;
        f.TypeName = "__c_fn_ptr";
        f.IsFunctionPointer = true;
        if (!retType.empty() || f.Rare.engaged()) f.Rare.mut().FuncPtrReturnTypeName = retType;
        f.FuncPtrReturnPointer = retPtr;
        if (!params.empty() || f.Rare.engaged()) f.Rare.mut().FuncPtrParams = std::move(params);
        return f;
    }

std::string LLVMBackend::CreateWinrtVtableStruct(const std::string& className, const std::string& ifaceName)
{
        std::string vtblName = className + "__" + ifaceName + "_comvtbl";
        if (!dataStructures.count(vtblName))
        {
            auto vp = []() { TypeAndValue::FuncPtrParam p; p.TypeName = "void"; p.Pointer = true; return p; };
            std::vector<DeclTypeAndValue> slots;
            slots.push_back(MakeWinrtSlot("QueryInterface", "i32", false, { vp(), vp(), vp() }));
            slots.push_back(MakeWinrtSlot("AddRef", "u32", false, { vp() }));
            slots.push_back(MakeWinrtSlot("Release", "u32", false, { vp() }));
            slots.push_back(MakeWinrtSlot("GetIids", "i32", false, { vp(), vp(), vp() }));
            slots.push_back(MakeWinrtSlot("GetRuntimeClassName", "i32", false, { vp(), vp() }));
            slots.push_back(MakeWinrtSlot("GetTrustLevel", "i32", false, { vp(), vp() }));

            const auto* methods = FindInterface(ifaceName);
            if (methods != nullptr)
            {
                for (const auto& m : *methods)
                {
                    std::vector<TypeAndValue::FuncPtrParam> params = { vp() };  // this
                    for (const auto& mp : m.Parameters)
                    {
                        TypeAndValue::FuncPtrParam p;
                        p.TypeName = mp.TypeName;
                        p.Pointer = mp.Pointer;
                        p.PointerDepth = mp.PointerDepth;
                        params.push_back(p);
                    }
                    // WinRT ABI: the slot returns HRESULT (i32); a non-void logical return is passed
                    // back through a trailing [out,retval] pointer (opaque void* in the slot type).
                    bool voidRet = (m.ReturnType.TypeName == "void" && !m.ReturnType.Pointer);
                    if (!voidRet) params.push_back(vp());
                    slots.push_back(MakeWinrtSlot(m.Name, "i32", false, params));
                }
            }

            CreateStructType(vtblName, slots);
        }

        auto* vtblTy = dataStructures.at(vtblName).StructType;
        std::string globalName = "__winrt_" + className + "_vtbl";
        auto* vtblGlobal = module->getNamedGlobal(globalName);
        if (!vtblGlobal)
            vtblGlobal = new llvm::GlobalVariable(*module, vtblTy, true,
                llvm::GlobalValue::InternalLinkage, nullptr, globalName);
        winrtClasses[className] = WinrtClassInfo{ ifaceName, vtblTy, vtblGlobal };
        return vtblName;
    }

void LLVMBackend::PrepareWinrtClass(const std::string& className, const std::string& ifaceName)
{
        CreateWinrtVtableStruct(className, ifaceName);
    }

const LLVMBackend::FunctionSymbol* LLVMBackend::FindWinrtMethod(const std::string& className, const InterfaceMethod& m)
{
        auto it = functionTable.find(m.Name);
        if (it == functionTable.end()) return nullptr;
        size_t expected = 1 + m.Parameters.size();
        for (const auto& sym : it->second)
        {
            if (sym.Parameters.size() != expected) continue;
            if (sym.Parameters[0].TypeName != className || !sym.Parameters[0].Pointer) continue;
            bool ok = true;
            for (size_t pi = 0; pi < m.Parameters.size(); pi++)
                if (sym.Parameters[1 + pi].TypeName != m.Parameters[pi].TypeName
                    || sym.Parameters[1 + pi].ValuePointerDepth()
                        != m.Parameters[pi].ValuePointerDepth()) { ok = false; break; }
            if (ok) return &sym;
        }
        return nullptr;
    }

bool LLVMBackend::IsHResultType(const std::string& typeName)
{
        return MangledBase(typeName) != typeName && MangledBase(typeName) == "HResult";
    }

void LLVMBackend::WireWinrtObject(llvm::Value* objPtr, const std::string& className)
{
        auto wi = winrtClasses.at(className);
        auto* objTy = dataStructures[className].StructType;
        auto* vtblFieldPtr = builder->CreateStructGEP(objTy, objPtr, 0, "lpVtbl");
        auto* vtblPtrTy = objTy->getStructElementType(0);
        builder->CreateStore(builder->CreateBitCast(wi.VtableInstance, vtblPtrTy), vtblFieldPtr);
        auto* rcFieldPtr = builder->CreateStructGEP(objTy, objPtr, 1, "__refcount");
        builder->CreateStore(builder->getInt32(1), rcFieldPtr);
    }

const LLVMBackend::DeclTypeAndValue* LLVMBackend::GetWinrtSlot(const std::string& className, const std::string& slotName) const
{
        auto wi = winrtClasses.find(className);
        if (wi == winrtClasses.end()) return nullptr;
        std::string vtblName = className + "__" + wi->second.InterfaceName + "_comvtbl";
        auto ds = dataStructures.find(vtblName);
        if (ds == dataStructures.end()) return nullptr;
        for (const auto& f : ds->second.StructFields)
            if (f.VariableName == slotName) return &f;
        return nullptr;
    }

llvm::Value* LLVMBackend::EmitWinrtSlotCall(const std::string& className, const std::string& slotName,
        const std::vector<llvm::Value*>& argVals, std::string& outResultType, bool& outResultPtr)
{
        auto wi = winrtClasses.at(className);
        auto* objTy = dataStructures[className].StructType;
        auto* vtblTy = wi.VtableType;
        std::string vtblName = className + "__" + wi.InterfaceName + "_comvtbl";
        auto& vtblSD = dataStructures[vtblName];

        unsigned slotIdx = 0;
        const DeclTypeAndValue* slot = nullptr;
        for (unsigned i = 0; i < vtblSD.StructFields.size(); i++)
            if (vtblSD.StructFields[i].VariableName == slotName) { slotIdx = i; slot = &vtblSD.StructFields[i]; break; }
        if (!slot || argVals.empty())
        {
            LogErrorMessage("EmitWinrtSlotCall: bad slot '{}' on '{}'",
                { slotName, SpellType(*this, TypeAndValue{ .TypeName = className }) });
            return nullptr;
        }

        // A value-returning interface method: build the HResult<T> wrapper around the ABI call.
        const InterfaceMethod* im = nullptr;
        if (slotIdx >= 6)
            if (const auto* methods = FindInterface(wi.InterfaceName))
                for (const auto& m : *methods) if (m.Name == slotName) { im = &m; break; }
        bool nonVoidIface = im && !(im->ReturnType.TypeName == "void" && !im->ReturnType.Pointer);

        llvm::Value* retvalAlloca = nullptr;
        std::string hresultTypeName;
        if (nonVoidIface)
        {
            auto rt = winrtSlotHResultType_.find(className + "::" + slotName);
            if (rt == winrtSlotHResultType_.end() || !dataStructures.count(rt->second))
            {
                LogErrorMessage("[winrt] '{}::{}' sugar needs HResult<{}> instantiated "
                    "(import \"com.cb\")", { SpellType(*this, TypeAndValue{ .TypeName = className }),
                    slotName, SpellType(*this, im->ReturnType) });
                return nullptr;
            }
            hresultTypeName = rt->second;
            auto* retElemTy = GetType(im->ReturnType);
            retvalAlloca = AllocaAtEntry(retElemTy, nullptr, "winrt.retval");
        }

        std::vector<llvm::Value*> callArgs = argVals;
        if (nonVoidIface)
            callArgs.push_back(builder->CreateBitCast(retvalAlloca, cflat_llvm::PointerTo(builder->getInt8Ty())));

        auto* objPtr = builder->CreateBitCast(argVals[0], cflat_llvm::PointerTo(objTy));
        auto* vtblFieldPtr = builder->CreateStructGEP(objTy, objPtr, 0);
        auto* vtblPtr = builder->CreateLoad(cflat_llvm::PointerTo(vtblTy), vtblFieldPtr);
        auto* slotPtr = builder->CreateStructGEP(vtblTy, vtblPtr, slotIdx);
        auto* fnPtr = builder->CreateLoad(BuildThinFnPtrType(*slot), slotPtr);
        llvm::Value* callRes = CreateIndirectCall(*slot, fnPtr, callArgs);

        if (!nonVoidIface)
        {
            // Infra method or void interface method: the raw return (slot's declared type).
            outResultType = slot->Rare.get().FuncPtrReturnTypeName;
            outResultPtr = slot->FuncPtrReturnPointer;
            return callRes;
        }

        // Package {hr = callRes, value = *retval} into the primed HResult<T>.
        auto* hrTy = dataStructures[hresultTypeName].StructType;
        auto* hrAlloca = AllocaAtEntry(hrTy, nullptr, "winrt.hr");
        builder->CreateStore(callRes, builder->CreateStructGEP(hrTy, hrAlloca, 0));
        auto* loadedVal = builder->CreateLoad(GetType(im->ReturnType), retvalAlloca);
        builder->CreateStore(loadedVal, builder->CreateStructGEP(hrTy, hrAlloca, 1));
        outResultType = hresultTypeName;
        outResultPtr = false;
        return builder->CreateLoad(hrTy, hrAlloca);
    }

void LLVMBackend::EmitWinrtRuntime(const std::string& className, const std::string& ifaceName,
        const std::string& vtblName)
{
        auto* objTy = dataStructures[className].StructType;
        auto* vtblTy = dataStructures[vtblName].StructType;
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* i32Ty = builder->getInt32Ty();

        // GUID constants: IUnknown, IInspectable, IAgileObject (every free-threaded WinRT object
        // answers to it), and this class's interface IID.
        uint8_t unkB[16], inspB[16], agileB[16], ifaceB[16];
        ParseUuidToBytes("00000000-0000-0000-C000-000000000046", unkB);
        ParseUuidToBytes("AF86E2E0-B12D-4C6A-9C5A-D7AA65101E90", inspB);
        ParseUuidToBytes("94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90", agileB);
        std::string ifaceUuid = GetTypeAnnotationArg(ifaceName, "uuid");
        bool haveIfaceIid = ParseUuidToBytes(ifaceUuid, ifaceB);
        auto* gUnk = EmitGuidGlobal(unkB);
        auto* gInsp = EmitGuidGlobal(inspB);
        auto* gAgile = EmitGuidGlobal(agileB);
        auto* gIface = haveIfaceIid ? EmitGuidGlobal(ifaceB) : nullptr;

        auto makeFn = [&](const std::string& nm, llvm::FunctionType* ty) {
            return llvm::Function::Create(ty, llvm::Function::InternalLinkage,
                "__winrt_" + className + "_" + nm, module.get());
        };
        std::string prefix = "__winrt_" + className + "_";

        // QueryInterface(i8* self, i8* riid, i8* ppv) -> i32
        auto* qiTy = llvm::FunctionType::get(i32Ty, { i8PtrTy, i8PtrTy, i8PtrTy }, false);
        auto* qiFn = makeFn("QueryInterface", qiTy);
        {
            auto* entry = llvm::BasicBlock::Create(*context, "entry", qiFn);
            auto* matchBB = llvm::BasicBlock::Create(*context, "match", qiFn);
            auto* noBB = llvm::BasicBlock::Create(*context, "nomatch", qiFn);
            llvm::IRBuilder<> b(entry);
            auto* self = qiFn->getArg(0);
            auto* riid = qiFn->getArg(1);
            auto* ppv = qiFn->getArg(2);

            // Compare two 8-byte halves of the 16-byte GUID (unaligned loads are fine on x64).
            auto guidEq = [&](llvm::Value* a, llvm::GlobalVariable* g) -> llvm::Value* {
                auto* i64Ty = b.getInt64Ty();
                auto* i64PtrTy = cflat_llvm::PointerTo(i64Ty);
                auto* aLo = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(a, i64PtrTy), llvm::MaybeAlign(1));
                auto* aHiPtr = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), a, 8);
                auto* aHi = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(aHiPtr, i64PtrTy), llvm::MaybeAlign(1));
                auto* gI8 = b.CreateBitCast(g, i8PtrTy);
                auto* bLo = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(gI8, i64PtrTy), llvm::MaybeAlign(1));
                auto* bHiPtr = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), gI8, 8);
                auto* bHi = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(bHiPtr, i64PtrTy), llvm::MaybeAlign(1));
                return b.CreateAnd(b.CreateICmpEQ(aLo, bLo), b.CreateICmpEQ(aHi, bHi));
            };

            llvm::Value* match = b.CreateOr(guidEq(riid, gUnk), guidEq(riid, gInsp));
            match = b.CreateOr(match, guidEq(riid, gAgile));
            if (gIface) match = b.CreateOr(match, guidEq(riid, gIface));
            b.CreateCondBr(match, matchBB, noBB);

            b.SetInsertPoint(matchBB);
            auto* objP = b.CreateBitCast(self, cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            b.CreateAtomicRMW(llvm::AtomicRMWInst::Add, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            b.CreateStore(self, b.CreateBitCast(ppv, cflat_llvm::PointerTo(i8PtrTy)));
            b.CreateRet(b.getInt32(0));

            b.SetInsertPoint(noBB);
            b.CreateStore(llvm::ConstantPointerNull::get(i8PtrTy),
                b.CreateBitCast(ppv, cflat_llvm::PointerTo(i8PtrTy)));
            b.CreateRet(b.getInt32((uint32_t)0x80004002));  // E_NOINTERFACE
        }

        // AddRef(i8* self) -> i32
        auto* refTy = llvm::FunctionType::get(i32Ty, { i8PtrTy }, false);
        auto* addRefFn = makeFn("AddRef", refTy);
        {
            auto* entry = llvm::BasicBlock::Create(*context, "entry", addRefFn);
            llvm::IRBuilder<> b(entry);
            auto* objP = b.CreateBitCast(addRefFn->getArg(0), cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            auto* old = b.CreateAtomicRMW(llvm::AtomicRMWInst::Add, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            b.CreateRet(b.CreateAdd(old, b.getInt32(1)));
        }

        // Release(i8* self) -> i32: atomic dec; free at zero (full dtor + operator delete).
        auto* releaseFn = makeFn("Release", refTy);
        {
            auto* entry = llvm::BasicBlock::Create(*context, "entry", releaseFn);
            auto* freeBB = llvm::BasicBlock::Create(*context, "free", releaseFn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "done", releaseFn);
            llvm::IRBuilder<> b(entry);
            auto* self = releaseFn->getArg(0);
            auto* objP = b.CreateBitCast(self, cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            auto* old = b.CreateAtomicRMW(llvm::AtomicRMWInst::Sub, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            auto* nw = b.CreateSub(old, b.getInt32(1));
            b.CreateCondBr(b.CreateICmpEQ(nw, b.getInt32(0)), freeBB, doneBB);

            b.SetInsertPoint(freeBB);
            if (auto* dtor = GetOrCreateFullDestructor(className))
                b.CreateCall(dtor->getFunctionType(), dtor,
                    { b.CreateBitCast(self, cflat_llvm::PointerTo(objTy)) });
            if (auto* del = GetFunction("operator delete"))
                b.CreateCall(del->getFunctionType(), del,
                    { b.CreateBitCast(self, del->getArg(0)->getType()) });
            b.CreateBr(doneBB);

            b.SetInsertPoint(doneBB);
            b.CreateRet(nw);
        }

        // IInspectable stubs: store null/zero out-params and return S_OK.
        auto emitInspStub = [&](const std::string& nm, unsigned outParams) {
            std::vector<llvm::Type*> ps(1 + outParams, i8PtrTy);
            auto* ty = llvm::FunctionType::get(i32Ty, ps, false);
            auto* fn = makeFn(nm, ty);
            auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
            llvm::IRBuilder<> b(entry);
            b.CreateRet(b.getInt32(0));
            return fn;
        };
        auto* getIidsFn = emitInspStub("GetIids", 2);
        auto* getNameFn = emitInspStub("GetRuntimeClassName", 1);
        auto* getTrustFn = emitInspStub("GetTrustLevel", 1);

        // Per-method thunks: bitcast i8* self to the object pointer and forward to the member fn.
        std::vector<llvm::Function*> thunks;
        const auto* methods = FindInterface(ifaceName);
        if (methods != nullptr)
        {
            for (const auto& m : *methods)
            {
                const FunctionSymbol* implSym = FindWinrtMethod(className, m);
                if (!implSym)
                {
                    LogErrorMessage("[winrt] class '{}' does not implement '{}::{}'",
                        { SpellType(*this, TypeAndValue{ .TypeName = className }),
                          SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), m.Name });
                    thunks.push_back(nullptr);
                    continue;
                }
                llvm::Function* impl = implSym->Function;
                auto* implTy = impl->getFunctionType();
                bool voidRet = (m.ReturnType.TypeName == "void" && !m.ReturnType.Pointer);
                bool implHResult = IsHResultType(implSym->ReturnType.TypeName);

                // A struct returned via the sret ABI (hidden pointer param) is not yet handled
                // by the wrapping thunk; diagnose rather than miscompile.
                if (impl->hasStructRetAttr())
                {
                    LogErrorMessage("[winrt] '{}::{}' returns a struct via the sret ABI, "
                        "which the WinRT thunk does not support yet",
                        { SpellType(*this, TypeAndValue{ .TypeName = className }), m.Name });
                    thunks.push_back(nullptr);
                    continue;
                }

                // WinRT thunk: i32 (i8* this, <in-params>, [RetType* retval]). It forwards to the
                // user method and adapts the result to (HRESULT, *retval).
                std::vector<llvm::Type*> ps;
                ps.push_back(i8PtrTy);  // this
                for (unsigned i = 1; i < implTy->getNumParams(); i++)
                    ps.push_back(implTy->getParamType(i));
                if (!voidRet) ps.push_back(i8PtrTy);  // retval out-pointer
                auto* ty = llvm::FunctionType::get(i32Ty, ps, false);
                auto* fn = makeFn(m.Name, ty);
                auto* entry = llvm::BasicBlock::Create(*context, "entry", fn);
                llvm::IRBuilder<> b(entry);

                std::vector<llvm::Value*> args;
                args.push_back(b.CreateBitCast(fn->getArg(0), implTy->getParamType(0)));
                for (unsigned i = 1; i < implTy->getNumParams(); i++) args.push_back(fn->getArg(i));
                auto* call = b.CreateCall(implTy, impl, args);

                if (voidRet)
                {
                    // void logical return: forward the impl's hr if it is HResult<void>, else S_OK.
                    b.CreateRet(implHResult ? b.CreateExtractValue(call, { 0u }) : b.getInt32(0));
                }
                else
                {
                    llvm::Value* hr;
                    llvm::Value* val;
                    if (implHResult) { hr = b.CreateExtractValue(call, { 0u }); val = b.CreateExtractValue(call, { 1u }); }
                    else             { hr = b.getInt32(0); val = call; }
                    auto* retPtr = b.CreateBitCast(fn->getArg(static_cast<unsigned>(fn->arg_size() - 1)), cflat_llvm::PointerTo(val->getType()));
                    b.CreateStore(val, retPtr);
                    b.CreateRet(hr);
                }
                thunks.push_back(fn);
            }
        }

        // Static vtable instance: a ConstantStruct of the generated functions, each bitcast to
        // the exact thin-fn-ptr type of its slot field.
        std::vector<llvm::Function*> slotFns = {
            qiFn, addRefFn, releaseFn, getIidsFn, getNameFn, getTrustFn };
        for (auto* t : thunks) slotFns.push_back(t);

        const auto& slotFields = dataStructures[vtblName].StructFields;
        std::vector<llvm::Constant*> entries;
        for (size_t i = 0; i < slotFields.size(); i++)
        {
            auto* slotTy = GetType(slotFields[i]);
            llvm::Constant* fnC = slotFns[i]
                ? (llvm::Constant*)llvm::ConstantExpr::getBitCast(slotFns[i], slotTy)
                : llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(slotTy));
            entries.push_back(fnC);
        }
        auto* init = llvm::ConstantStruct::get(vtblTy, entries);
        auto* vtblGlobal = module->getNamedGlobal(prefix + "vtbl");
        if (!vtblGlobal)
            vtblGlobal = new llvm::GlobalVariable(*module, vtblTy, true,
                llvm::GlobalValue::InternalLinkage, nullptr, prefix + "vtbl");
        vtblGlobal->setInitializer(init);

        winrtClasses[className] = WinrtClassInfo{ ifaceName, vtblTy, vtblGlobal };
    }

std::string LLVMBackend::WinrtSimpleName(const std::string& fullName)
{
        auto dot = fullName.rfind('.');
        return dot == std::string::npos ? fullName : fullName.substr(dot + 1);
    }

void LLVMBackend::MapWinrtTypeForSlot(const cflat_winmd::TypeRef& t, std::string& outName, bool& outPtr)
{
        if (t.pointerDepth > 0 || t.isArray || t.isGenericVar || !t.genericArgs.empty())
        {
            outName = "void"; outPtr = true; return;
        }
        std::string fund = cflat_winmd::WinrtFundamentalToCFlat(t.fullName);
        if (!fund.empty())
        {
            if (fund == "string" || fund == "object") { outName = "void"; outPtr = true; return; }
            // Guid maps to core/guid.cb's 16-byte `Guid` by value when that type is in scope;
            // without it (guid.cb not imported) degrade to an opaque pointer (REFGUID-style).
            if (fund == "Guid" && !dataStructures.count("Guid")) { outName = "void"; outPtr = true; return; }
            // The typeMap yields user-facing CFlat spellings; the backend's direct type
            // resolution uses internal names for floats (i32/u32/... already match).
            if (fund == "f32") fund = "float";
            else if (fund == "f64") fund = "double";
            outName = fund; outPtr = false; return;
        }
        if (auto e = winrtEnumUnderlying_.find(t.fullName); e != winrtEnumUnderlying_.end())
        {
            outName = e->second; outPtr = false; return;
        }
        if (winrtValueStructs_.count(t.fullName) && dataStructures.count(t.fullName))
        {
            outName = t.fullName; outPtr = false; return;
        }
        outName = "void"; outPtr = true;   // interface / class / forward -> opaque thin pointer
    }

bool LLVMBackend::WinrtRequiresReaches(const std::string& fullName,
        const std::unordered_map<std::string, const cflat_winmd::Interface*>& byName,
        const char* target, std::set<std::string>& seen)
{
        auto it = byName.find(fullName);
        if (it == byName.end()) return false;
        for (const std::string& req : it->second->requires_)
        {
            if (WinrtSimpleName(req) == target) return true;
            if (seen.insert(req).second && WinrtRequiresReaches(req, byName, target, seen)) return true;
        }
        return false;
    }

void LLVMBackend::CollectComBaseMethods(const cflat_winmd::Interface& iface,
        const std::unordered_map<std::string, const cflat_winmd::Interface*>& byName,
        std::set<std::string>& seen, std::vector<cflat_winmd::Method>& out)
{
        for (const std::string& req : iface.requires_)
        {
            std::string rs = WinrtSimpleName(req);
            if (rs == "IUnknown" || rs == "IInspectable") continue;
            if (!seen.insert(req).second) continue;
            auto it = byName.find(req);
            if (it != byName.end()) CollectComBaseMethods(*it->second, byName, seen, out);
        }
        for (const cflat_winmd::Method& m : iface.methods) out.push_back(m);
    }

bool LLVMBackend::BuildWinrtInterfaceStructs(const std::string& thinName,
        const std::vector<cflat_winmd::Method>& methods, const std::string& lspDesc,
        const std::string& fileForLsp, bool inspectable)
{
        std::string vtblName = thinName + "Vtbl";
        // A forward/opaque shell for the thin pointer may already exist (created by type
        // resolution); fill it rather than bail. Only skip when it is already fully built.
        auto filled = [&](const std::string& n) {
            auto it = dataStructures.find(n);
            return it != dataStructures.end() && !it->second.StructFields.empty();
        };
        if (filled(thinName)) return false;

        auto vp = []() { TypeAndValue::FuncPtrParam p; p.TypeName = "void"; p.Pointer = true; return p; };
        std::vector<DeclTypeAndValue> slots;
        slots.push_back(MakeWinrtSlot("QueryInterface", "i32", false, { vp(), vp(), vp() }));
        slots.push_back(MakeWinrtSlot("AddRef", "u32", false, { vp() }));
        slots.push_back(MakeWinrtSlot("Release", "u32", false, { vp() }));
        if (inspectable)
        {
            slots.push_back(MakeWinrtSlot("GetIids", "i32", false, { vp(), vp(), vp() }));
            slots.push_back(MakeWinrtSlot("GetRuntimeClassName", "i32", false, { vp(), vp() }));
            slots.push_back(MakeWinrtSlot("GetTrustLevel", "i32", false, { vp(), vp() }));
        }
        for (const cflat_winmd::Method& m : methods)
        {
            std::vector<TypeAndValue::FuncPtrParam> params = { vp() };   // this
            for (const cflat_winmd::Param& mp : m.params)
            {
                TypeAndValue::FuncPtrParam p;
                MapWinrtTypeForSlot(mp.type, p.TypeName, p.Pointer);
                params.push_back(p);
            }
            // A non-void logical return is passed back through a trailing [out,retval] pointer
            // ONLY for the WinRT implicit-HRESULT projection. Raw-COM methods (Win32 metadata)
            // return HRESULT explicitly and already list every out-param, so nothing is appended.
            bool voidRet = (m.returnType.fullName == "Void" && m.returnType.pointerDepth == 0);
            if (m.hresultImplicit && !voidRet) params.push_back(vp());
            slots.push_back(MakeWinrtSlot(m.name, "i32", false, params));
        }
        if (!filled(vtblName)) CreateStructType(vtblName, slots);

        DeclTypeAndValue lp;
        lp.VariableName = "lpVtbl";
        lp.TypeName = vtblName;
        lp.Pointer = true;
        CreateStructType(thinName, { lp });
        winrtThinInterfaces_.insert(thinName);
        if (auto* s = GetSymbolSink())
        {
            TypeAndValue thinType;
            thinType.TypeName = thinName;
            const std::string displayThinName = SpellType(*this, thinType);
            s->Register(SymbolKind::Struct, thinName, fileForLsp, 0, 0, lspDesc,
                        {}, {}, displayThinName);
            // Register each real interface method as a "<Interface>.<Method>" member so --symbol
            // and dot-completion expose the WinRT call surface. `methods` is already the flattened
            // vtable-order list with the synthetic IUnknown/IInspectable base slots excluded, so
            // QueryInterface/AddRef/Release never appear here. The signature uses the logical WinRT
            // spelling (declared return + in/out params), matching how the docs describe the call.
            for (const cflat_winmd::Method& m : methods)
            {
                std::string sig = m.returnType.Spelling() + " " + m.name + "(";
                bool first = true;
                for (const cflat_winmd::Param& p : m.params)
                {
                    if (!first) sig += ", ";
                    first = false;
                    if (p.dir == cflat_winmd::ParamDir::Out) sig += "out ";
                    sig += p.type.Spelling();
                    if (!p.name.empty()) sig += " " + p.name;
                }
                sig += ")";
                s->Register(SymbolKind::Function, thinName + "." + m.name, fileForLsp, 0, 0, sig,
                            {}, {}, displayThinName + "." + m.name);
            }
        }
        return true;
    }

bool LLVMBackend::IsWinrtThinInterface(const std::string& name) const
{
        return winrtThinInterfaces_.count(name) != 0;
    }

llvm::Value* LLVMBackend::EmitWinrtThinSlotCall(llvm::Value* objPtr, const std::string& thinName,
        const std::string& slotName, const std::vector<llvm::Value*>& extraArgs)
{
        auto dsIt = dataStructures.find(thinName);
        std::string vtblName = thinName + "Vtbl";
        auto vtblIt = dataStructures.find(vtblName);
        if (dsIt == dataStructures.end() || vtblIt == dataStructures.end())
        {
            LogErrorMessage("EmitWinrtThinSlotCall: '{}' is not a built WinRT interface",
                { SpellType(*this, TypeAndValue{ .TypeName = thinName }) });
            return nullptr;
        }
        auto* objTy = dsIt->second.StructType;     // { <vtbl>* }
        auto* vtblTy = vtblIt->second.StructType;
        const auto& slots = vtblIt->second.StructFields;

        unsigned slotIdx = 0;
        const DeclTypeAndValue* slot = nullptr;
        for (unsigned i = 0; i < slots.size(); i++)
            if (slots[i].VariableName == slotName) { slotIdx = i; slot = &slots[i]; break; }
        if (!slot)
        {
            LogErrorMessage("EmitWinrtThinSlotCall: no slot '{}' on '{}'", { slotName,
                SpellType(*this, TypeAndValue{ .TypeName = thinName }) });
            return nullptr;
        }

        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* typedObj = builder->CreateBitCast(objPtr, cflat_llvm::PointerTo(objTy));
        auto* vtblFieldPtr = builder->CreateStructGEP(objTy, typedObj, 0);
        auto* vtblPtr = builder->CreateLoad(cflat_llvm::PointerTo(vtblTy), vtblFieldPtr);
        auto* slotPtr = builder->CreateStructGEP(vtblTy, vtblPtr, slotIdx);
        auto* fnPtr = builder->CreateLoad(BuildThinFnPtrType(*slot), slotPtr);

        std::vector<llvm::Value*> callArgs;
        callArgs.push_back(builder->CreateBitCast(objPtr, i8PtrTy));
        for (auto* a : extraArgs) callArgs.push_back(a);
        return CreateIndirectCall(*slot, fnPtr, callArgs);
    }

cflat_winmd::TypeRef LLVMBackend::SubstWinrtVar(const cflat_winmd::TypeRef& t,
        const std::vector<cflat_winmd::TypeRef>& args)
{
        if (t.isGenericVar)
        {
            cflat_winmd::TypeRef r =
                (t.genericVarIndex >= 0 && (size_t)t.genericVarIndex < args.size()) ? args[t.genericVarIndex] : t;
            r.pointerDepth += t.pointerDepth;
            r.isArray = r.isArray || t.isArray;
            return r;
        }
        if (!t.genericArgs.empty())
        {
            cflat_winmd::TypeRef r = t;
            for (auto& g : r.genericArgs) g = SubstWinrtVar(g, args);
            return r;
        }
        return t;
    }

bool LLVMBackend::CFlatArgToWinrtTypeRef(const std::string& cflatName, cflat_winmd::TypeRef& out, std::string& err)
{
        // Normalize the few safe C aliases onto the explicit-width family.
        std::string n = cflatName;
        if (n == "int") n = "i32";
        else if (n == "uint") n = "u32";
        else if (n == "float") n = "f32";
        else if (n == "double") n = "f64";

        std::string w = cflat_winmd::CFlatToWinrtFundamental(n);
        if (!w.empty()) { out.fullName = w; return true; }

        // Named imported winmd type (interface / struct / enum / delegate / runtime class). WinMD
        // types are registered under their fully-qualified name, so this is an exact match - after
        // expanding a `using` alias, which is how a type ARGUMENT names one (the mangled
        // instantiation name keeps the alias spelling; only the WinRT signature needs the real one).
        std::string resolved = ResolveTypeAlias(cflatName);
        if (IsWinrtFullName(resolved)) { out.fullName = resolved; return true; }

        err = "cannot map type argument '" + cflatName + "' to a WinRT type (use an explicit-width "
              "scalar like i32/u32/f32/f64/bool/string/object, or the FULLY-QUALIFIED name of an "
              "imported winmd type such as Windows.Foundation.IStringable)";
        return false;
    }

bool LLVMBackend::IsWinrtFullName(const std::string& fullName) const
{
        for (const auto& i : winrtConsumedModel_.interfaces)   if (i.fullName == fullName) return true;
        for (const auto& s : winrtConsumedModel_.structs)      if (s.fullName == fullName) return true;
        for (const auto& e : winrtConsumedModel_.enums)        if (e.fullName == fullName) return true;
        for (const auto& d : winrtConsumedModel_.delegates)    if (d.fullName == fullName) return true;
        for (const auto& rc : winrtConsumedModel_.runtimeClasses) if (rc.fullName == fullName) return true;
        return false;
    }

bool LLVMBackend::InstantiateWinrtGenericInterface(const std::string& base,
        const std::vector<std::string>& cflatArgs, const std::string& mangledName)
{
        auto it = winrtGenericTemplates_.find(base);
        if (it == winrtGenericTemplates_.end()) return false;
        const cflat_winmd::Interface& tpl = it->second;
        if (auto ds = dataStructures.find(mangledName);
            ds != dataStructures.end() && !ds->second.StructFields.empty())
            return true;   // already fully instantiated
        if (verbose) std::cout << "[winmd] instantiate parameterized interface " << mangledName << "\n";

        if (cflatArgs.size() != tpl.genericParams.size())
        {
            LogErrorMessage("'{}<...>' expects {} type argument(s), got {}",
                { SpellType(*this, TypeAndValue{ .TypeName = base }),
                  std::to_string(tpl.genericParams.size()), std::to_string(cflatArgs.size()) });
            return true;   // handled (it IS a winmd generic), just mis-arity
        }

        std::vector<cflat_winmd::TypeRef> argRefs;
        for (const auto& a : cflatArgs)
        {
            cflat_winmd::TypeRef r;
            std::string err;
            if (!CFlatArgToWinrtTypeRef(a, r, err))
            {
                LogRawError(SpellType(*this, TypeAndValue{ .TypeName = base }) + "<...>: " + err);
                return true;
            }
            argRefs.push_back(r);
        }

        std::vector<cflat_winmd::Method> methods;
        for (const auto& m : tpl.methods)
        {
            cflat_winmd::Method nm = m;
            nm.returnType = SubstWinrtVar(m.returnType, argRefs);
            for (auto& p : nm.params) p.type = SubstWinrtVar(p.type, argRefs);
            methods.push_back(std::move(nm));
        }
        BuildWinrtInterfaceStructs(mangledName, methods, "interface " + tpl.fullName, winrtConsumedLspFile_);

        // Derive and stash the parameterized IID (shared algorithm; see WinmdSignature).
        cflat_winmd::TypeRef inst;
        inst.fullName = tpl.fullName;
        inst.genericArgs = argRefs;
        uint8_t img[16];
        std::string err;
        if (cflat_winmd::DerivePiid(inst, winrtConsumedModel_, img, err))
        {
            std::array<uint8_t, 16> a;
            for (int i = 0; i < 16; i++) a[i] = img[i];
            winrtInstanceIid_[mangledName] = a;
        }
        else
        {
            LogRawError("PIID derivation for '" + SpellType(*this,
                TypeAndValue{ .TypeName = mangledName }) + "': " + err);
        }
        return true;
    }

const cflat_winmd::Delegate* LLVMBackend::FindWinrtDelegate(const std::string& fullName) const
{
        for (const auto& d : winrtConsumedModel_.delegates)
            if (d.fullName == fullName) return &d;
        return nullptr;
    }

std::vector<llvm::Type*> LLVMBackend::WinrtDelegateInvokeParamTypes(const cflat_winmd::Method& invoke)
{
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Type*> out;
        for (const cflat_winmd::Param& p : invoke.params)
        {
            std::string nm; bool ptr = false;
            MapWinrtTypeForSlot(p.type, nm, ptr);
            if (ptr) { out.push_back(i8PtrTy); continue; }
            TypeAndValue tv; tv.TypeName = nm; tv.Pointer = false;
            out.push_back(GetType(tv));
        }
        return out;
    }

void LLVMBackend::BuildWinrtDelegateType(const std::string& mangled, const cflat_winmd::Method& invoke,
        const uint8_t iidBytes[16])
{
        EnsureClosureLifetimeRegistered();
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* i32Ty = builder->getInt32Ty();
        auto* closureTy = GetClosureFatPtrType();

        // vtbl = 4 opaque code pointers (WinRT reinterprets it as the delegate C vtable).
        auto* vtblTy = llvm::StructType::create(*context,
            { i8PtrTy, i8PtrTy, i8PtrTy, i8PtrTy }, "winrtdel_" + mangled + "_vtbl");
        auto* objTy = llvm::StructType::create(*context,
            { cflat_llvm::PointerTo(vtblTy), i32Ty, closureTy }, "winrtdel_" + mangled);

        // GUID globals: IUnknown, IAgileObject, and this delegate's IID.
        uint8_t unkB[16], agileB[16];
        ParseUuidToBytes("00000000-0000-0000-C000-000000000046", unkB);
        ParseUuidToBytes("94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90", agileB);
        auto* gUnk = EmitGuidGlobal(unkB);
        auto* gAgile = EmitGuidGlobal(agileB);
        auto* gIid = EmitGuidGlobal(iidBytes);

        auto makeFn = [&](const std::string& nm, llvm::FunctionType* ty) {
            return llvm::Function::Create(ty, llvm::Function::InternalLinkage,
                "__winrtdel_" + mangled + "_" + nm, module.get());
        };

        // QueryInterface(i8* self, i8* riid, i8* ppv) -> i32
        auto* qiFn = makeFn("QueryInterface",
            llvm::FunctionType::get(i32Ty, { i8PtrTy, i8PtrTy, i8PtrTy }, false));
        {
            auto* entry = llvm::BasicBlock::Create(*context, "entry", qiFn);
            auto* matchBB = llvm::BasicBlock::Create(*context, "match", qiFn);
            auto* noBB = llvm::BasicBlock::Create(*context, "nomatch", qiFn);
            llvm::IRBuilder<> b(entry);
            auto* self = qiFn->getArg(0);
            auto* riid = qiFn->getArg(1);
            auto* ppv = qiFn->getArg(2);
            auto guidEq = [&](llvm::Value* a, llvm::GlobalVariable* g) -> llvm::Value* {
                auto* i64Ty = b.getInt64Ty();
                auto* i64PtrTy = cflat_llvm::PointerTo(i64Ty);
                auto* aLo = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(a, i64PtrTy), llvm::MaybeAlign(1));
                auto* aHiPtr = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), a, 8);
                auto* aHi = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(aHiPtr, i64PtrTy), llvm::MaybeAlign(1));
                auto* gI8 = b.CreateBitCast(g, i8PtrTy);
                auto* bLo = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(gI8, i64PtrTy), llvm::MaybeAlign(1));
                auto* bHiPtr = b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), gI8, 8);
                auto* bHi = b.CreateAlignedLoad(i64Ty, b.CreateBitCast(bHiPtr, i64PtrTy), llvm::MaybeAlign(1));
                return b.CreateAnd(b.CreateICmpEQ(aLo, bLo), b.CreateICmpEQ(aHi, bHi));
            };
            llvm::Value* match = b.CreateOr(guidEq(riid, gUnk), guidEq(riid, gAgile));
            match = b.CreateOr(match, guidEq(riid, gIid));
            b.CreateCondBr(match, matchBB, noBB);

            b.SetInsertPoint(matchBB);
            auto* objP = b.CreateBitCast(self, cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            b.CreateAtomicRMW(llvm::AtomicRMWInst::Add, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            b.CreateStore(self, b.CreateBitCast(ppv, cflat_llvm::PointerTo(i8PtrTy)));
            b.CreateRet(b.getInt32(0));

            b.SetInsertPoint(noBB);
            b.CreateStore(llvm::ConstantPointerNull::get(i8PtrTy),
                b.CreateBitCast(ppv, cflat_llvm::PointerTo(i8PtrTy)));
            b.CreateRet(b.getInt32((uint32_t)0x80004002));   // E_NOINTERFACE
        }

        // AddRef(i8* self) -> i32
        auto* addRefFn = makeFn("AddRef", llvm::FunctionType::get(i32Ty, { i8PtrTy }, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", addRefFn));
            auto* objP = b.CreateBitCast(addRefFn->getArg(0), cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            auto* old = b.CreateAtomicRMW(llvm::AtomicRMWInst::Add, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            b.CreateRet(b.CreateAdd(old, b.getInt32(1)));
        }

        // Release(i8* self) -> i32: destruct the owned closure and free at zero.
        auto* releaseFn = makeFn("Release", llvm::FunctionType::get(i32Ty, { i8PtrTy }, false));
        {
            auto* entry = llvm::BasicBlock::Create(*context, "entry", releaseFn);
            auto* freeBB = llvm::BasicBlock::Create(*context, "free", releaseFn);
            auto* doneBB = llvm::BasicBlock::Create(*context, "done", releaseFn);
            llvm::IRBuilder<> b(entry);
            auto* self = releaseFn->getArg(0);
            auto* objP = b.CreateBitCast(self, cflat_llvm::PointerTo(objTy));
            auto* rcP = b.CreateStructGEP(objTy, objP, 1);
            auto* old = b.CreateAtomicRMW(llvm::AtomicRMWInst::Sub, rcP, b.getInt32(1),
                llvm::MaybeAlign(), llvm::AtomicOrdering::Monotonic);
            auto* nw = b.CreateSub(old, b.getInt32(1));
            b.CreateCondBr(b.CreateICmpEQ(nw, b.getInt32(0)), freeBB, doneBB);

            b.SetInsertPoint(freeBB);
            if (auto* cdtor = module->getFunction("__closure_fat_ptr.dtor"))
                b.CreateCall(cdtor->getFunctionType(), cdtor, { b.CreateStructGEP(objTy, objP, 2) });
            if (auto* del = GetFunction("operator delete"))
                b.CreateCall(del->getFunctionType(), del, { b.CreateBitCast(self, del->getArg(0)->getType()) });
            b.CreateBr(doneBB);

            b.SetInsertPoint(doneBB);
            b.CreateRet(nw);
        }

        // Invoke(i8* self, <mapped invoke params...>) -> i32. Forward to the closure (env-last).
        std::vector<llvm::Type*> paramTys = WinrtDelegateInvokeParamTypes(invoke);
        std::vector<llvm::Type*> invokeSig = { i8PtrTy };
        for (auto* t : paramTys) invokeSig.push_back(t);
        auto* invokeFn = makeFn("Invoke", llvm::FunctionType::get(i32Ty, invokeSig, false));
        {
            llvm::IRBuilder<> b(llvm::BasicBlock::Create(*context, "entry", invokeFn));
            auto* objP = b.CreateBitCast(invokeFn->getArg(0), cflat_llvm::PointerTo(objTy));
            auto* cloP = b.CreateStructGEP(objTy, objP, 2);
            auto* code = b.CreateLoad(i8PtrTy, b.CreateStructGEP(closureTy, cloP, 0), "clo_code");
            llvm::Value* env = b.CreateLoad(i8PtrTy, b.CreateStructGEP(closureTy, cloP, 1), "clo_env");

            // Strip the OWNED tag (low bit) off the env before invoking - an owning heap env
            // carries the tag (lambda Option A) but the closure code expects a clean pointer.
            auto* envInt = b.CreatePtrToInt(env, b.getInt64Ty());
            auto* masked = b.CreateAnd(envInt, b.getInt64(~(uint64_t)1));
            env = b.CreateIntToPtr(masked, i8PtrTy, "env_untagged");

            std::vector<llvm::Type*> cloSig = paramTys;
            cloSig.push_back(i8PtrTy);   // trailing env
            auto* cloFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(*context), cloSig, false);
            auto* cloFn = b.CreateBitCast(code, cflat_llvm::PointerTo(cloFnTy), "clo_fn");
            std::vector<llvm::Value*> cloArgs;
            cloArgs.reserve(cloArgs.size() + paramTys.size());
            for (size_t i = 0; i < paramTys.size(); i++) cloArgs.push_back(invokeFn->getArg(1 + (unsigned)i));
            cloArgs.push_back(env);
            b.CreateCall(cloFnTy, cloFn, cloArgs);
            b.CreateRet(b.getInt32(0));   // S_OK
        }

        std::vector<llvm::Constant*> entries = {
            llvm::ConstantExpr::getBitCast(qiFn, i8PtrTy),
            llvm::ConstantExpr::getBitCast(addRefFn, i8PtrTy),
            llvm::ConstantExpr::getBitCast(releaseFn, i8PtrTy),
            llvm::ConstantExpr::getBitCast(invokeFn, i8PtrTy) };
        auto* init = llvm::ConstantStruct::get(vtblTy, entries);
        auto* vtblGlobal = new llvm::GlobalVariable(*module, vtblTy, true,
            llvm::GlobalValue::InternalLinkage, init, "__winrtdel_" + mangled + "_vtbl_inst");

        winrtDelegateObjTy_[mangled] = objTy;
        winrtDelegateVtbl_[mangled] = vtblGlobal;
    }

llvm::Value* LLVMBackend::EmitWinrtDelegateObject(const std::string& base,
        const std::vector<std::string>& cflatArgs, llvm::Value* closureFat)
{
        const cflat_winmd::Delegate* tpl = FindWinrtDelegate(base);
        if (!tpl)
        {
            LogErrorMessage("winrtDelegate: '{}' is not an imported WinRT delegate type "
                     "(import the .winmd that declares it)",
                { SpellType(*this, TypeAndValue{ .TypeName = base }) });
            return nullptr;
        }
        if (cflatArgs.size() != tpl->genericParams.size())
        {
            LogErrorMessage("winrtDelegate: '{}' expects {} type argument(s), got {}",
                { SpellType(*this, TypeAndValue{ .TypeName = base }),
                  std::to_string(tpl->genericParams.size()), std::to_string(cflatArgs.size()) });
            return nullptr;
        }
        if (!(tpl->invoke.returnType.fullName == "Void" && tpl->invoke.returnType.pointerDepth == 0))
        {
            LogErrorMessage("winrtDelegate: '{}' has a non-void Invoke return, which the "
                     "projection does not support yet (only void-returning handlers)",
                { SpellType(*this, TypeAndValue{ .TypeName = base }) });
            return nullptr;
        }

        std::string mangled = MangleGenericInstance(*this, base, cflatArgs);

        // Substitute the generic Invoke signature with the concrete type arguments.
        std::vector<cflat_winmd::TypeRef> argRefs;
        for (const auto& a : cflatArgs)
        {
            cflat_winmd::TypeRef r; std::string err;
            if (!CFlatArgToWinrtTypeRef(a, r, err))
            {
                LogRawError("winrtDelegate " + SpellType(*this,
                    TypeAndValue{ .TypeName = base }) + "<...>: " + err);
                return nullptr;
            }
            argRefs.push_back(r);
        }
        cflat_winmd::Method invoke = tpl->invoke;
        for (auto& p : invoke.params) p.type = SubstWinrtVar(p.type, argRefs);

        // Derive the delegate IID: stored (non-generic) or PIID (parameterized).
        uint8_t iidBytes[16];
        if (cflatArgs.empty())
        {
            if (!ParseUuidToBytes(tpl->iid, iidBytes))
            {
                LogErrorMessage("winrtDelegate: delegate '{}' has no IID in metadata",
                    { SpellType(*this, TypeAndValue{ .TypeName = base }) });
                return nullptr;
            }
        }
        else
        {
            cflat_winmd::TypeRef inst; inst.fullName = tpl->fullName; inst.genericArgs = argRefs;
            std::string err;
            if (!cflat_winmd::DerivePiid(inst, winrtConsumedModel_, iidBytes, err))
            {
                LogRawError("winrtDelegate PIID for '" + SpellType(*this,
                    TypeAndValue{ .TypeName = mangled }) + "': " + err);
                return nullptr;
            }
        }

        if (!winrtDelegateObjTy_.count(mangled))
            BuildWinrtDelegateType(mangled, invoke, iidBytes);
        auto* objTy = winrtDelegateObjTy_[mangled];
        auto* vtblGlobal = winrtDelegateVtbl_[mangled];

        if (!GetFunction("operator new"))
        {
            LogErrorMessage("winrtDelegate: 'operator new' unavailable (import a core library first)");
            return nullptr;
        }
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* closureTy = GetClosureFatPtrType();

        // Allocate the object.
        uint64_t sz = module->getDataLayout().getTypeAllocSize(objTy);
        NamedVariable szArg;
        szArg.Primary = builder->getInt64(sz);
        szArg.BaseType = builder->getInt64Ty();
        auto* raw = CreateOverloadedFunctionCall("operator new", { szArg });
        auto* objP = builder->CreateBitCast(raw, cflat_llvm::PointerTo(objTy), "winrtdel.obj");

        // lpVtbl = &vtbl, refcount = 1.
        builder->CreateStore(builder->CreateBitCast(vtblGlobal, objTy->getStructElementType(0)),
            builder->CreateStructGEP(objTy, objP, 0));
        builder->CreateStore(builder->getInt32(1), builder->CreateStructGEP(objTy, objP, 1));

        // Clone the closure into the object so it owns an independent env (destructed on Release).
        llvm::Value* owned = closureFat;
        if (auto* copyFn = module->getFunction("__closure_fat_ptr.copy"))
            owned = builder->CreateCall(copyFn->getFunctionType(), copyFn, { closureFat }, "clo_clone");
        builder->CreateStore(owned, builder->CreateStructGEP(objTy, objP, 2));

        return builder->CreateBitCast(objP, i8PtrTy, "winrtdel.i8");
    }

void LLVMBackend::RegisterWinrtModel(const cflat_winmd::Model& model, const std::string& fileForLsp)
{
        using namespace cflat_winmd;

        // Retain everything imported so the signature encoder can resolve nested named type args
        // (an enum/struct/interface used as a generic argument) when deriving a PIID later.
        winrtConsumedLspFile_ = fileForLsp;
        for (const auto& i : model.interfaces)    winrtConsumedModel_.interfaces.push_back(i);
        for (const auto& s : model.structs)       winrtConsumedModel_.structs.push_back(s);
        for (const auto& e : model.enums)         winrtConsumedModel_.enums.push_back(e);
        for (const auto& d : model.delegates)     winrtConsumedModel_.delegates.push_back(d);
        for (const auto& rc : model.runtimeClasses) winrtConsumedModel_.runtimeClasses.push_back(rc);

        // Pass A: enums. Record the underlying scalar (for type mapping) and expose members as
        // named constants "<Simple>_<Member>" (first-writer-wins). Deliberately NOT qualified: a
        // member is a VALUE (a global constant, never a type), so it cannot displace a type and
        // cannot reach the bad-IR class that qualification exists to kill; and a dotted name in
        // expression position is member access, so "Ns.Enum_Member" would not even be spellable.
        for (const Enum& e : model.enums)
        {
            std::string under = WinrtFundamentalToCFlat(e.underlying);
            if (under != "i32" && under != "u32" && under != "i64" && under != "u64") under = "i32";
            winrtEnumUnderlying_[e.fullName] = under;
            std::string simple = WinrtSimpleName(e.fullName);
            bool wide = (under == "i64" || under == "u64");
            for (const EnumMember& m : e.members)
            {
                std::string name = simple + "_" + m.name;
                if (globalNamedVariable.count(name)) continue;
                TypeAndValue tv; tv.TypeName = wide ? "i64" : "i32"; tv.VariableName = name;
                llvm::Constant* c = wide
                    ? (llvm::Constant*)builder->getInt64((uint64_t)m.value)
                    : (llvm::Constant*)builder->getInt32((uint32_t)(int32_t)m.value);
                CreateGlobalVariable(tv, c);
                if (auto* s = GetSymbolSink())
                    s->Register(SymbolKind::Variable, name, fileForLsp, 0, 0,
                                SpellType(*this, tv) + " " + name, {}, {}, name);
            }
        }

        // Pass B: value structs, under their full name. Shells first so a field can reference a
        // peer struct by value. Nothing to skip - a fully-qualified name cannot collide with a
        // program's own `struct Rect`, so both types coexist.
        for (const Struct& st : model.structs)
        {
            winrtValueStructs_.insert(st.fullName);
            if (!dataStructures.count(st.fullName)) CreateStructType(st.fullName, {});
        }
        for (const Struct& st : model.structs)
        {
            std::vector<DeclTypeAndValue> fields;
            for (const Field& f : st.fields)
            {
                DeclTypeAndValue d;
                d.VariableName = f.name;
                MapWinrtTypeForSlot(f.type, d.TypeName, d.Pointer);
                fields.push_back(d);
            }
            CreateStructType(st.fullName, fields);   // fills the shell created above
            if (auto* s = GetSymbolSink())
            {
                TypeAndValue structType;
                structType.TypeName = st.fullName;
                const std::string displayStructName = SpellType(*this, structType);
                s->Register(SymbolKind::Struct, st.fullName, fileForLsp, 0, 0,
                            "struct " + displayStructName, {}, {}, displayStructName);
            }
        }

        // Pass C: interfaces -> COM vtable struct (flat IInspectable layout) + thin pointer struct.
        // Generic interfaces (IVector<T>, IMap<K,V>, ...) cannot be lowered until their type args
        // are known, so they are stashed as templates (keyed by full name) and instantiated on
        // demand by InstantiateWinrtGenericInterface.
        std::unordered_map<std::string, const cflat_winmd::Interface*> byName;
        for (const Interface& iface : model.interfaces) byName[iface.fullName] = &iface;

        size_t registered = 0, deferredGeneric = 0;
        for (const Interface& iface : model.interfaces)
        {
            const std::string& regName = iface.fullName;
            if (!iface.genericParams.empty())
            {
                deferredGeneric++;
                if (!winrtGenericTemplates_.count(regName)) winrtGenericTemplates_[regName] = iface;
                continue;
            }
            // Classic-COM (IUnknown-rooted, not IInspectable) interfaces from Win32 metadata use the
            // 3-slot IUnknown header and inline their single-inheritance base methods into the vtable.
            // WinRT interfaces (implicit IInspectable base) keep the 6-slot header + own methods only.
            std::set<std::string> s1, s2;
            bool unknownRooted = WinrtRequiresReaches(iface.fullName, byName, "IUnknown", s1)
                              && !WinrtRequiresReaches(iface.fullName, byName, "IInspectable", s2);
            bool ok;
            if (unknownRooted)
            {
                std::vector<cflat_winmd::Method> flat;
                std::set<std::string> seen;
                CollectComBaseMethods(iface, byName, seen, flat);
                ok = BuildWinrtInterfaceStructs(regName, flat, "interface " + iface.fullName, fileForLsp, false);
            }
            else
            {
                ok = BuildWinrtInterfaceStructs(regName, iface.methods, "interface " + iface.fullName, fileForLsp);
            }
            if (ok) registered++;
        }

        // Deferrals are surfaced under -v, not silently dropped (per the projection plan).
        // Runtime-class activation, delegates, and generic interfaces are not yet projected.
        if (verbose)
            std::cout << std::format(
                "[winmd] {}: registered {} interface(s), {} struct(s), {} enum(s); deferred {} generic interface(s), {} runtime class(es), {} delegate(s)\n",
                fileForLsp, registered, model.structs.size(), model.enums.size(),
                deferredGeneric, model.runtimeClasses.size(), model.delegates.size());
    }

bool LLVMBackend::CompileWinmdFile(const std::string& path)
{
        cflat_winmd::Model model;
        std::string err;
        if (!cflat_winmd::ReadWinmd(path, model, err))
        {
            LogRawError("Failed to read WinRT metadata '" + path + "': " + err);
            return false;
        }
        RegisterWinrtModel(model, path);
        return true;
    }

bool LLVMBackend::WinmdInstantiateSelfTest(const std::string& path, std::string& report)
{
        // The constructor already brought up context/module/builder; no Init() here.
        cflat_winmd::Model model;
        std::string err;
        if (!cflat_winmd::ReadWinmd(path, model, err)) { report = "read failed: " + err + "\n"; return false; }
        RegisterWinrtModel(model, path);

        struct Case { const char* base; std::vector<std::string> args; const char* iid; };
        std::vector<Case> cases = {
            { "Windows.Foundation.IReference",                  { "i32" }, "548cefbd-bc8a-5fa0-8df2-957440fc8bf4" },
            { "Windows.Foundation.Collections.IVector",         { "i32" }, "b939af5b-b45d-5489-9149-61442c1905fe" },
            { "Windows.Foundation.Collections.IVectorView",     { "i32" }, "8d720cdf-3934-5d3f-9a55-40e8063b086a" },
            { "Windows.Foundation.Collections.IIterable",       { "i32" }, "81a643fb-f51c-5565-83c4-f96425777b66" },
        };

        bool allOk = true;
        for (const auto& c : cases)
        {
            if (!winrtGenericTemplates_.count(c.base)) { report += std::string("[skip] ") + c.base + " (not in winmd)\n"; continue; }
            std::string mangled = MangleGenericInstance(*this, c.base, c.args);
            InstantiateWinrtGenericInterface(c.base, c.args, mangled);

            auto iidIt = winrtInstanceIid_.find(mangled);
            std::string got = iidIt != winrtInstanceIid_.end()
                ? cflat_winmd::FormatGuidImage(iidIt->second.data()) : "(none)";
            auto vtbl = dataStructures.find(mangled + "Vtbl");
            size_t slots = vtbl != dataStructures.end() ? vtbl->second.StructFields.size() : 0;
            bool ok = (got == c.iid) && slots >= 6;
            allOk = allOk && ok;
            report += std::format("[{}] {} -> {} ({} vtbl slots){}\n", ok ? " ok " : "FAIL",
                mangled, got, slots, ok ? "" : std::string("  want ") + c.iid);
        }
        report += allOk ? "\nALL PASS\n" : "\nFAILURES PRESENT\n";
        return allOk;
    }

cflat_winmd::TypeRef LLVMBackend::CFlatTypeToWinrt(const TypeAndValue& tv)
{
        cflat_winmd::TypeRef t;
        std::string w = cflat_winmd::CFlatToWinrtFundamental(tv.TypeName);
        if (!w.empty())
        {
            t.fullName = w;
            if (tv.Pointer && w != "string" && w != "object") t.pointerDepth = 1;
        }
        else if (FindTypeAnnotation(tv.TypeName, "uuid") || winrtClasses.count(tv.TypeName))
            t.fullName = tv.TypeName;
        else
            t.fullName = "Object";
        return t;
    }

bool LLVMBackend::EmitWinmd(const std::string& path, const std::string& assemblyName)
{
        cflat_winmd::Model model;

        for (const auto& [name, methods] : interfaceTable)
        {
            std::string iid = GetTypeAnnotationArg(name, "uuid");
            if (iid.empty()) continue;   // only [uuid]-bearing interfaces describe a winmd type
            cflat_winmd::Interface iface;
            iface.fullName = name;
            iface.iid = iid;
            for (const auto& m : methods)
            {
                cflat_winmd::Method wm;
                wm.name = m.Name;
                wm.returnType = CFlatTypeToWinrt(m.ReturnType);
                for (const auto& p : m.Parameters)
                {
                    cflat_winmd::Param wp;
                    wp.type = CFlatTypeToWinrt(p);
                    wm.params.push_back(std::move(wp));
                }
                iface.methods.push_back(std::move(wm));
            }
            model.interfaces.push_back(std::move(iface));
        }

        for (const auto& [cls, info] : winrtClasses)
        {
            cflat_winmd::RuntimeClass rc;
            rc.fullName = cls;
            rc.defaultInterface = info.InterfaceName;
            rc.interfaces.push_back(info.InterfaceName);
            rc.activatable = true;
            model.runtimeClasses.push_back(std::move(rc));
        }

        if (model.interfaces.empty() && model.runtimeClasses.empty())
        {
            LogErrorMessage("--emit-winmd: no [winrt] interfaces or classes found to emit");
            return false;
        }

        std::string err;
        if (!cflat_winmd::WriteWinmd(model, assemblyName, path, err))
        {
            LogRawError("Failed to emit winmd '" + path + "': " + err);
            return false;
        }
        if (verbose)
            std::cout << std::format("[winmd] wrote {} ({} interface(s), {} runtime class(es))\n",
                path, model.interfaces.size(), model.runtimeClasses.size());
        return true;
    }

bool LLVMBackend::CheckWinmd(const std::string& path)
{
        cflat_winmd::Model model;
        std::string err;
        if (!cflat_winmd::ReadWinmd(path, model, err))
        {
            LogRawError("Failed to read WinRT metadata '" + path + "': " + err);
            return false;
        }
        if (verbose)
            std::cout << std::format("[winmd] {}: {} interfaces, {} structs, {} enums, {} delegates, {} runtime classes\n",
                path, model.interfaces.size(), model.structs.size(), model.enums.size(),
                model.delegates.size(), model.runtimeClasses.size());
        return true;
    }

int LLVMBackend::InterfaceDtorSlotIndex(const std::string& ifaceName) const
{
        size_t methodCount = 0;
        if (const auto* methods = FindInterface(ifaceName))
            methodCount = methods->size();
        return (int)(1 + methodCount + InterfaceFieldCount(ifaceName));
    }

llvm::Value* LLVMBackend::EmitInterfaceFieldAddress(llvm::Value* fatVal, const std::string& ifaceName,
                                           const std::string& fieldName, llvm::Type* fieldType)
{
        int fieldIdx = InterfaceFieldIndex(ifaceName, fieldName);
        if (fieldIdx < 0) return nullptr;

        size_t methodCount = 0;
        if (const auto* methods = FindInterface(ifaceName))
            methodCount = methods->size();

        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        llvm::Value* vtablePtr = builder->CreateExtractValue(fatVal, { 0u }, "iface_vtable");
        llvm::Value* dataPtr   = builder->CreateExtractValue(fatVal, { 1u }, "iface_data");

        auto* slot = builder->CreateGEP(ptrTy, vtablePtr,
            builder->getInt32((int)(1 + methodCount + fieldIdx)), "iface_fld_slot");
        auto* offPtr = builder->CreateLoad(ptrTy, slot, "iface_fld_offptr");
        auto* off    = builder->CreatePtrToInt(offPtr, builder->getInt64Ty(), "iface_fld_off");
        auto* bytePtr = builder->CreateGEP(builder->getInt8Ty(), dataPtr, off, "iface_fld_bytes");
        // Re-GEP at the field type (a zero-index no-op) so GetTypeFromStorage - which reads a
        // GEP's element type - sees the field type rather than i8, and loads/stores get it right.
        return builder->CreateGEP(fieldType, bytePtr, builder->getInt32(0), "iface_fld_addr");
    }

void LLVMBackend::DeleteInterfaceValue(llvm::Value* fatVal, const std::string& ifaceName, llvm::Value* fatStorage)
{
        auto fatTy = GetFatPtrType();
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());

        llvm::Value* vtablePtr = builder->CreateExtractValue(fatVal, { 0u }, "iface_vtable");
        llvm::Value* dataPtr   = builder->CreateExtractValue(fatVal, { 1u }, "iface_data");

        auto* nullPtr   = llvm::ConstantPointerNull::get(ptrTy);
        auto* dataIsNull = builder->CreateICmpEQ(dataPtr, nullPtr, "iface_data_isnull");
        auto* liveBB  = CreateBasicBlock("iface_del_live");
        auto* afterBB = CreateBasicBlock("iface_del_after");
        builder->CreateCondBr(dataIsNull, afterBB, liveBB);

        // Live: dispatch the destructor through the vtable, guarding a null slot.
        builder->SetInsertPoint(liveBB);
        auto* dtorSlot = builder->CreateGEP(ptrTy, vtablePtr,
            builder->getInt32(InterfaceDtorSlotIndex(ifaceName)), "iface_dtor_slot");
        auto* dtorFn   = builder->CreateLoad(ptrTy, dtorSlot, "iface_dtor");
        auto* dtorIsNull = builder->CreateICmpEQ(dtorFn, nullPtr, "iface_dtor_isnull");
        auto* callBB = CreateBasicBlock("iface_del_dtor");
        auto* freeBB = CreateBasicBlock("iface_del_free");
        builder->CreateCondBr(dtorIsNull, freeBB, callBB);

        builder->SetInsertPoint(callBB);
        auto* dtorTy = llvm::FunctionType::get(builder->getVoidTy(), { ptrTy }, false);
        builder->CreateCall(dtorTy, dtorFn, { dataPtr });
        builder->CreateBr(freeBB);

        builder->SetInsertPoint(freeBB);
        NamedVariable ptrArg;
        ptrArg.Primary  = dataPtr;
        ptrArg.BaseType = ptrTy;
        if (GetFunction("operator delete"))
            CreateOverloadedFunctionCall("operator delete", { ptrArg });
        builder->CreateBr(afterBB);

        builder->SetInsertPoint(afterBB);
        // Null the operand's data field so a second delete sees a null pointer and no-ops.
        if (fatStorage != nullptr)
        {
            auto* dataField = builder->CreateStructGEP(fatTy, fatStorage, 1);
            builder->CreateStore(nullPtr, dataField);
        }
    }

bool LLVMBackend::IsStringLiteralConstant(llvm::Constant* c) const
{
        return stringLiteralLenByPtr.count(c) > 0;
    }

// A string literal plus a constant offset past its terminator (`"n=" + 5`): a read of bytes the
// literal does not contain, never the text the source spells. An offset inside the literal keeps
// C's suffix meaning (`"xyz" + 1` is "yz"), as test_basic.cb pins.
bool LLVMBackend::IsStringLiteralOffset(llvm::Value* value) const
{
    // A '?:' join of two arms is a phi or select: an offset arm makes the joined pointer an offset too.
    if (auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(value))
    {
        for (llvm::Value* incoming : phi->incoming_values())
            if (IsStringLiteralOffset(incoming)) return true;
        return false;
    }
    if (auto* select = llvm::dyn_cast_or_null<llvm::SelectInst>(value))
        return IsStringLiteralOffset(select->getTrueValue()) || IsStringLiteralOffset(select->getFalseValue());
    auto* offset = llvm::dyn_cast_or_null<llvm::GEPOperator>(value);
    if (offset == nullptr) return false;
    auto* base = llvm::dyn_cast<llvm::GlobalVariable>(offset->getPointerOperand());
    if (base == nullptr || !IsStringLiteralConstant(base)) return false;
    auto* text = llvm::dyn_cast<llvm::ArrayType>(base->getValueType());
    auto* index = llvm::dyn_cast<llvm::ConstantInt>(offset->getOperand(offset->getNumOperands() - 1));
    // A runtime offset reads whatever bytes it lands on, so it is never the text the source spells;
    // a constant one is refused only past the terminator (`"xyz" + 1` stays legal).
    return text != nullptr && (index == nullptr || index->getSExtValue() >= static_cast<int64_t>(text->getNumElements()));
}

llvm::Value* LLVMBackend::WrapStringLiteralAsString(llvm::Value* strLitPtr)
{
        // 'literal + n' is pointer arithmetic: the bytes it points at are not the text the source spells.
        if (IsStringLiteralOffset(strLitPtr))
            LogError("cannot convert a string literal plus an integer to 'string': '+' is pointer "
                     "arithmetic here, not concatenation; use \"n=\" + toString(5) or an interpolated string");
        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (!strTy) return strLitPtr;

        auto* c = llvm::dyn_cast<llvm::Constant>(strLitPtr);
        if (c)
        {
            auto it = stringLiteralLenByPtr.find(c);
            if (it != stringLiteralLenByPtr.end())
            {
                llvm::Value* strVal = llvm::UndefValue::get(strTy);
                strVal = builder->CreateInsertValue(strVal, strLitPtr, { 0u });
                strVal = builder->CreateInsertValue(strVal, builder->getInt32(it->second), { 1u });
                return strVal;
            }
        }

        // Not a known literal: derive the length at runtime. A terminated block is no more
        // usable than no block at all; emitting there would produce invalid IR.
        if (!IsInsertBlockLive())
        {
            llvm::Value* strVal = llvm::UndefValue::get(strTy);
            strVal = builder->CreateInsertValue(strVal, strLitPtr, { 0u });
            strVal = builder->CreateInsertValue(strVal, builder->getInt32(0), { 1u });
            return strVal;
        }

        if (!VisibleOperatorCandidates("operator string", "char").empty())
        {
            // Save/restore the post-call flag channel: this injected call must not clobber
            // flags the caller is mid-statement consuming from its own pending call.
            TypeAndValue savedReturnType = lastCallReturnType;
            bool savedReturnsOwned = lastCallReturnsOwned;

            NamedVariable argNV;
            argNV.Primary = strLitPtr;
            argNV.BaseType = strLitPtr->getType();
            argNV.TypeAndValue.TypeName = "char";
            argNV.TypeAndValue.Pointer = true;
            llvm::Value* result = CreateOverloadedConversionOperatorCall(
                "operator string", { argNV }, "char");

            lastCallReturnType = savedReturnType;
            lastCallReturnsOwned = savedReturnsOwned;
            return result;
        }

        // No operator string overload registered (string.cb not imported): derive length
        // via a direct strlen call, non-owning.
        auto* strlenFn = GetOrDeclareStrlen();
        auto* len64 = builder->CreateCall(strlenFn, { strLitPtr }, "charptr_strlen");
        auto* len32 = builder->CreateTrunc(len64, builder->getInt32Ty(), "charptr_len32");

        llvm::Value* strVal = llvm::UndefValue::get(strTy);
        strVal = builder->CreateInsertValue(strVal, strLitPtr, { 0u });
        strVal = builder->CreateInsertValue(strVal, len32, { 1u });
        return strVal;
    }

llvm::Value* LLVMBackend::CoerceCharPointerToString(llvm::Value* rawPtr)
{
        if (rawPtr == nullptr) return rawPtr;
        auto* c = llvm::dyn_cast<llvm::Constant>(rawPtr);
        if (c != nullptr && IsStringLiteralConstant(c))
            return WrapStringLiteralAsString(rawPtr);
        if (IsStringLiteralOffset(rawPtr))
            return WrapStringLiteralAsString(rawPtr);
        if (!VisibleOperatorCandidates("operator string", "char").empty())
        {
            NamedVariable argNV;
            argNV.Primary = rawPtr;
            argNV.BaseType = rawPtr->getType();
            argNV.TypeAndValue.TypeName = "char";
            argNV.TypeAndValue.Pointer = true;
            return CreateOverloadedConversionOperatorCall("operator string", { argNV }, "char");
        }
        return WrapStringLiteralAsString(rawPtr);
    }

llvm::Function* LLVMBackend::GetOrDeclareStrlen()
{
        if (auto* fn = module->getFunction("strlen"))
            return fn;
        auto* i64Ty = builder->getInt64Ty();
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* fnTy = llvm::FunctionType::get(i64Ty, { ptrTy }, false);
        return llvm::Function::Create(fnTy, llvm::Function::ExternalLinkage, "strlen", module.get());
    }

llvm::Value* LLVMBackend::EmitOwnedStringDeepCopy(llvm::Value* value)
{
        auto* strTy = llvm::StructType::getTypeByName(*context, "string");
        if (strTy == nullptr || value == nullptr || value->getType() != strTy) return value;
        if (!GetFunction("operator new")) return value;

        auto* srcPtr = builder->CreateExtractValue(value, { 0u }, "cpyptr");
        // Mask off the OWNED high bit before using _len as a byte count.
        auto* srcLen = builder->CreateAnd(
            builder->CreateExtractValue(value, { 1u }, "cpylenraw"),
            builder->getInt32(0x7FFFFFFF), "cpylen");
        auto* len64 = builder->CreateZExt(srcLen, builder->getInt64Ty());
        auto* allocSize = builder->CreateAdd(len64, builder->getInt64(1), "cpybufsz");

        NamedVariable szArg;
        szArg.Primary  = allocSize;
        szArg.BaseType = builder->getInt64Ty();
        auto* rawPtr  = CreateOverloadedFunctionCall("operator new", { szArg });
        auto* heapPtr = builder->CreateBitCast(rawPtr, cflat_llvm::PointerTo(builder->getInt8Ty()), "cpybuf");
        // Copy exactly _len bytes (0 is a safe no-op for an empty source), then NUL-terminate.
        builder->CreateMemCpy(heapPtr, llvm::MaybeAlign(1), srcPtr, llvm::MaybeAlign(1), len64);
        auto* termPtr = builder->CreateInBoundsGEP(builder->getInt8Ty(), heapPtr, { len64 }, "cpyterm");
        builder->CreateStore(builder->getInt8(0), termPtr);

        auto* ownedLen = builder->CreateOr(srcLen, builder->getInt32(0x80000000), "cpyownedlen");
        llvm::Value* out = llvm::UndefValue::get(strTy);
        out = builder->CreateInsertValue(out, heapPtr, { 0u });
        out = builder->CreateInsertValue(out, ownedLen, { 1u });
        return out;
    }

void LLVMBackend::DiagnoseExplicitMoveToBorrowParam(const std::string& functionName,
        const std::string& paramName, const std::string& paramType, bool paramIsMove,
        const NamedVariable& arg)
{
        if (!arg.IsExplicitMove || paramIsMove) return;
        // Owns a resource? A destructor on the value type is the general signal; the
        // owning-* flags cover the cases (string locals, move params) that lack one.
        // TypeHasDestructor only sees a USER-declared dtor, so a value type that owns via a
        // SYNTHESIZED dtor (e.g. Holder{unique T*}, with no hand-written ~) slips through -
        // IsOwningValueType closes that gap (it forces the memberwise dtor and checks it).
        if (!(arg.IsOwningString || arg.IsOwningStruct || arg.IsOwning
              || TypeHasDestructor(arg.TypeAndValue.TypeName)
              || IsOwningValueType(arg.TypeAndValue.TypeName))) return;
        LogErrorMessage(
            "call to '{}': parameter '{}' BORROWS its argument, so '{} {}' transfers nothing - "
            "the callee never takes ownership and the value would be orphaned. Drop the '{}', "
            "or declare the parameter '{} {}'.",
            { SpellFunctionSymbol(*this, functionName), paramName,
                    "move", arg.CallerName.empty() ? SpellType(*this, arg.TypeAndValue) : arg.CallerName.get(),
              "move", "move", SpellType(*this, TypeAndValue{ .TypeName = paramType }) });
    }

void LLVMBackend::DiagnoseExplicitMoveToBorrowParam(const std::string& functionName,
        const TypeAndValue& param, const NamedVariable& arg, bool foreignCxxCallee)
{
        // A `unique`-typed parameter is a sink even without the `move` keyword: the type
        // itself says the callee takes ownership, so an explicit `move` at the call site is fine.
        // An inferred owning-value sink (body unconditionally moves the param, owning concrete
        // type) is likewise a real sink, so `move` into it transfers rather than "nothing".
        bool inferredSinkConsumes = param.IsConsumeInferredSink
            && OwningSinkConsumesConcrete(param);
        bool foreignCxxPointerSink = foreignCxxCallee && param.Pointer && !param.IsAlias
            && !param.IsRvalueRef && !param.IsCxxRefToPointer && !param.CxxConstRef();
        bool paramIsSink = param.IsMove
            || param.IsRvalueRef
            || (!param.Pointer && !param.IsAlias && IsCoreUniqueType(param.TypeName))
            || (!param.Pointer && !param.IsAlias
                && IsCxxUniquePtrPointee(CxxUniquePtrPointee(param.TypeName)))
            // A foreign C++ class or holder taken by value gets a constructed parameter temp.
            // Explicit `move x` transfers its fields with their C++ move constructors.
            || (!param.Pointer && !param.IsAlias
                && (IsForeignNontrivialCxxClass(param.TypeName)
                    || HasForeignNontrivialCxxField(param.TypeName)))
            || foreignCxxPointerSink
            || inferredSinkConsumes
            || (OwningSinkConsumesConcrete(param) && IsOwningValueOrClosureType(param.TypeName));
        DiagnoseExplicitMoveToBorrowParam(
            functionName, param.VariableName, param.TypeName, paramIsSink, arg);
    }

void LLVMBackend::RejectOwningTempUniqueFieldIntoSinkParam(const std::string& functionName,
        const TypeAndValue& param, const NamedVariable& arg)
{
        bool coreUniqueValueParam = !param.Pointer
            && (IsCoreUniqueType(param.TypeName) || MangledBase(param.TypeName) == "unique");
        bool paramClaimsOwnership = coreUniqueValueParam
            || (param.Pointer && !param.IsAlias
                && (param.IsMove
                    || param.IsUnique));
        // A `move I` parameter gets its join boxed: look for the field behind each arm's box. The
        // constructor of unique<I> takes a value its caller has checked already.
        const bool boxedField = param.IsInterface && param.IsMove && !param.IsAlias && !arg.MovableTempField
            && !IsCoreUniqueType(functionName)
            && (llvm::isa_and_nonnull<llvm::PHINode>(arg.Primary) || FindNullCoalesceJoin(arg.Primary) != nullptr)
            && BoxedJoinCarriesOwningTempUniqueField(arg.Primary);
        if (!paramClaimsOwnership && !boxedField) return;
        if (!boxedField && !JoinCarriesOwningTempUniqueField(arg.Primary))
        {
            // Callee still below its call site: defer this destination like the others.
            RecordDeferredTempUniqueFieldSinkEscape(arg.Primary, functionName, param.VariableName);
            return;
        }
        LogRawError(DescribeTempUniqueFieldSinkEscape(SpellFunctionSymbol(*this, functionName),
                                                     param.VariableName));
    }

LLVMBackend::TypeAndValue LLVMBackend::FuncPtrParamAsTypeAndValue(const TypeAndValue::FuncPtrParam& p,
        size_t index) const
{
        TypeAndValue tv;
        if (p.FunctionTypeSignature != nullptr)
            tv = *p.FunctionTypeSignature;
        else
            tv.TypeName = p.TypeName;
        tv.Pointer  = p.Pointer || p.IsArrayView;
        tv.IsArrayView = p.IsArrayView;
        // FuncPtrParam stores a view's thin pointer in PointerDepth too; TypeAndValue stores
        // the element depth, so remove that representation level when reconstructing the param.
        tv.PointerDepth = p.IsArrayView && p.PointerDepth > 0
            ? p.PointerDepth - 1 : p.PointerDepth;
        tv.ElemPointer = tv.Pointer && p.PointerDepth >= 2;
        if (p.ConstMask >= 0) tv.ConstMask = static_cast<uint32_t>(p.ConstMask);
        tv.IsInterface = IsInterfaceType(p.TypeName);
        tv.IsAlias = p.IsAlias;
        tv.IsRvalueRef = p.IsRvalueRef;
        tv.IsCxxRefToPointer = p.IsCxxRefToPointer;
        if (p.IsCxxRefToPointer)
            tv.CxxRefLevel = static_cast<int8_t>(p.PointerDepth);
        else if ((p.IsAlias || p.IsRvalueRef) && IsCxxRecord(p.TypeName))
            tv.MarkCxxRef();
        tv.AllocAlignValue = p.AllocAlignValue;
        tv.IsOwningSink = p.IsOwningSink;
        tv.IsConsumeInferredSink = p.IsConsumeInferredSink;
        tv.IsReturnInferredSink = p.IsReturnInferredSink;
        tv.IsWriteInferredSink = p.IsWriteInferredSink;
        // Diagnostics print the alias the user wrote; TypeName keeps the resolved base for analysis.
        if (!p.AliasSpelling.empty()) tv.Rare.mut().DiagnosticTypeName = FuncPtrAliasParamSpelling(p);
        // A param whose funcptr TYPE spells `move` takes the DECLARED move path, exactly as a
        // direct call does. An INFERRED sink leaves IsMove false - see ApplyFuncPtrSinkTransfer.
        tv.IsMove = p.IsMove;
        // 0-based, matching the indirect call site's own DiagnoseExplicitMoveToBorrowParam.
        tv.VariableName = std::to_string(index);
        return tv;
}

void LLVMBackend::ApplyFuncPtrSinkTransfer(const std::string& functionName,
        const std::vector<TypeAndValue::FuncPtrParam>& params,
        const std::vector<NamedVariable>& args, bool beforeCall)
{
        if (beforeCall) RegisterOwnedStringRvalueArguments(args);
        bool anySink = false;
        for (const auto& p : params)
            anySink = anySink || p.IsOwningSink || p.IsConsumeInferredSink || p.IsMove;
        const bool hasDeferredDiagnostic = beforeCall
            && std::any_of(args.begin(), args.end(), [](const auto& arg) {
                return std::any_of(arg.ConditionalMoveSources.begin(),
                    arg.ConditionalMoveSources.end(), [](const auto& source) {
                        return !source.DeferredDiagnostic.empty();
                    });
            });
        const bool checkConsumes = beforeCall && !consumeLog_.empty();
        if (!anySink && !hasDeferredDiagnostic && !checkConsumes) return;
        // A DECLARED `move` param takes the same ApplyMoveParamTransfer path a direct call takes
        // (FuncPtrParamAsTypeAndValue carries IsMove); an INFERRED sink keeps IsMove false.
        std::vector<TypeAndValue> synth;
        for (size_t i = 0; i < params.size(); i++)
        {
            synth.push_back(FuncPtrParamAsTypeAndValue(params[i], i));
            // An unnamed function<> parameter reads as its position in sink diagnostics, not '0'.
            synth.back().VariableName = std::format("parameter {}", i + 1);
        }
        if (!anySink && !hasDeferredDiagnostic)
        {
            CheckConsumedCallArguments(synth, args, /*calleeIsMethod*/ false);
            return;
        }
        ApplyMoveParamTransfer(functionName, synth, args, /*paramsCarryAllocAlign*/ true,
            /*calleeIsMethod*/ false, beforeCall);
}

void LLVMBackend::LogBorrowedPointerMoveSinkError(const std::string& sourceDescription,
        const std::string& parameterName, const std::string& functionName,
        const std::string& declaredName, bool suggestMoveParameter) const
{
        if (!suggestMoveParameter)
        {
            LogErrorMessage(
                "cannot move {} into move parameter '{}' of '{}' - the caller may still "
                "own this pointer and will free it on scope exit. Move it from its actual "
                "owner instead.",
                { sourceDescription, parameterName, functionName });
            return;
        }
        LogErrorMessage(
            "cannot move {} into move parameter '{}' of '{}' - the caller may still "
            "own this pointer and will free it on scope exit. Move it from its actual "
            "owner instead, or declare "
            "'{}' as 'move {}' if this function owns it.",
            { sourceDescription, parameterName, functionName, declaredName, declaredName });
}

void LLVMBackend::LogOwningLocalCopyMoveSinkError(const std::string& sourceName,
        const std::string& ownerName, const std::string& parameterName,
        const std::string& functionName, const llvm::Value* ownerStorage) const
{
        // A `move` parameter owns its pointee exactly as a local does; name the binding kind by
        // storage, so a local shadowing a parameter name still reads "local".
        const bool ownerIsParameter = ownerStorage != nullptr ? IsFunctionParameterStorage(ownerStorage)
                                                              : IsFunctionParameter(ownerName);
        const std::string ownerKind = ownerIsParameter ? "parameter" : "local";
        LogErrorMessage(
            "cannot move borrowed pointer '{}' (copied from owning {} '{}') into move parameter "
            "'{}' of '{}' - '{}' still owns the pointee and frees it on scope exit. Pass '{}' "
            "itself with 'move {}' to transfer ownership, or pass a pointer that is not a copy.",
            { sourceName, ownerKind, ownerName, parameterName, functionName, ownerName,
              ownerName, ownerName });
}

bool LLVMBackend::BindingKeepsOwnershipOfBoxedObject(const NamedVariable* nv) const
{
        if (nv == nullptr) return false;
        if (!nv->RareFields.get().BorrowedUniqueField.empty()) return true;
        if (nv->Storage == nullptr) return false;
        bool isCoreUniqueValue = IsCoreUniqueType(nv->TypeAndValue.TypeName)
            && !nv->TypeAndValue.Pointer;
        if (nv->IsUniqueFieldAlias || nv->TypeAndValue.IsUnique || isCoreUniqueValue)
            return true;
        if (nv->Primary != nullptr
            && FindUniqueFieldBorrowResult(nv->Primary) != nullptr
            && !nv->TypeAndValue.IsMove)
            return true;
        if (!llvm::isa<llvm::AllocaInst>(nv->Storage)) return false;
        if (nv->IsOwning) return true;
        if (nv->BorrowsOwnedElement && !nv->CoalesceRebound) return true;
        if (nv->InheritedKeepsOwner) return true;
        if (JoinArmsStillKeepOwner(*nv)) return true;
        // A rebind retires declaration-time borrow/copy proofs before their fallbacks can apply.
        if (nv->PointerRebound) return false;
        if (nv->IsBorrowed && !nv->BorrowedOrigin.empty()
            && !BorrowProofRetiredByRebind(*nv)) return true;
        if (OwningLocalCopyStillAliases(*nv)) return true;
        // Compare storage identity because an inner local can shadow a parameter's name.
        return !nv->TypeAndValue.IsMove && IsFunctionParameterStorage(nv->Storage);
}

bool LLVMBackend::JoinArmsStillKeepOwner(const NamedVariable& nv, int depth) const
{
        if (!nv.JoinKeepsOwner || nv.RareFields.get().JoinKeepsOwnerSlots.empty()) return false;
        // The depth bound prevents cycles from being mistaken for a complete owner proof.
        if (depth > 4) return false;
        for (auto* slot : nv.RareFields.get().JoinKeepsOwnerSlots)
        {
            if (slot == nullptr || slot == nv.Storage) return false;
            const auto* arm = FindVariableByStorage(slot);
            NamedVariable externalArm;
            if (arm == nullptr)
                if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(slot))
                {
                    externalArm = GetGlobalVariableNV(global->getName().str());
                    arm = &externalArm;
                }
            if (arm == nullptr)
                if (const auto* fieldRead = FindUniqueFieldReadValueSource(slot))
                    arm = &fieldRead->Variable;
            if (arm == nullptr)
                if (const auto* fieldRead = FindUniqueFieldReadSource(slot))
                    arm = &fieldRead->Variable;
            if (arm == nullptr)
                if (const auto* stored = FindStoredPointerJoinOwnerValue(slot);
                    stored != nullptr && stored->IsFieldOwnerValue)
                    continue;
            if (arm == nullptr)
                if (const auto* stored = FindStoredPointerJoinOwnerValue(slot))
                {
                    NamedVariable nested;
                    nested.JoinKeepsOwner = true;
                    if (!stored->Source.empty()) nested.RareFields.mut().JoinKeepsOwnerSource = stored->Source;
                    if (!stored->Slots.empty()) nested.RareFields.mut().JoinKeepsOwnerSlots = stored->Slots;
                    if (!JoinArmsStillKeepOwner(nested, depth + 1)) return false;
                    continue;
                }
            // Recheck each arm after binding so a later rebind retires its old proof.
            if (arm == nullptr || arm->PointerRebound) return false;
            if (arm->JoinKeepsOwner)
            {
                if (!JoinArmsStillKeepOwner(*arm, depth + 1)) return false;
                continue;
            }
            if (!BindingKeepsOwnershipOfBoxedObject(arm)) return false;
        }
        return true;
}

struct NonLocalViewStoragePath
{
    const llvm::Value* Root = nullptr;
    std::vector<const llvm::Value*> Indices;
};

static bool PointerSlotHasEscaped(const llvm::AllocaInst* slot)
{
    if (slot == nullptr) return true;
    for (const auto* user : slot->users())
    {
        if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(user))
        {
            if (load->getPointerOperand()->stripPointerCasts() == slot) continue;
            return true;
        }
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user))
        {
            if (store->getPointerOperand()->stripPointerCasts() == slot) continue;
            return true;
        }
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user))
            if (const llvm::Function* callee = call->getCalledFunction(); callee != nullptr)
            {
                const auto name = callee->getName();
                if (name.starts_with("llvm.dbg.") || name.starts_with("llvm.lifetime.")) continue;
            }
        return true;
    }
    return false;
}

static bool NonLocalFieldPathMatches(const std::string& pattern, const std::string& value)
{
    size_t p = 0;
    size_t v = 0;
    while (p < pattern.size() && v < value.size())
    {
        if (p + 2 < pattern.size() && pattern[p] == '['
            && pattern[p + 1] == '*' && pattern[p + 2] == ']')
        {
            if (value[v] != '[') return false;
            const size_t close = value.find(']', v + 1);
            if (close == std::string::npos || close == v + 1) return false;
            p += 3;
            v = close + 1;
            continue;
        }
        if (pattern[p++] != value[v++]) return false;
    }
    return p == pattern.size() && v == value.size();
}

static bool NonLocalFieldPathsAlias(const std::string& left, const std::string& right)
{
    return left == right || NonLocalFieldPathMatches(left, right)
        || NonLocalFieldPathMatches(right, left);
}

static bool SameProvenNonLocalViewPath(const NonLocalViewStoragePath& left,
        const NonLocalViewStoragePath& right);

static bool CollectNonLocalViewStorageCandidates(const llvm::Value* value,
        const llvm::Function* function, std::unordered_set<const llvm::Value*>& active,
        std::vector<NonLocalViewStoragePath>& candidates, unsigned depth = 0)
{
    if (value == nullptr || depth > 32) return false;
    value = value->stripPointerCasts();
    if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;
    if (!active.insert(value).second) return false;
    bool resolved = true;
    if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
    {
        std::vector<NonLocalViewStoragePath> bases;
        resolved = CollectNonLocalViewStorageCandidates(gep->getPointerOperand(), function,
            active, bases, depth + 1);
        if (resolved)
        {
            for (auto& path : bases)
                for (auto index = gep->idx_begin(); index != gep->idx_end(); ++index)
                    path.Indices.push_back(index->get());
            candidates.insert(candidates.end(), bases.begin(), bases.end());
        }
    }
    else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
    {
        const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(
            load->getPointerOperand()->stripPointerCasts());
        if (function == nullptr || slot == nullptr || !slot->getAllocatedType()->isPointerTy()
            || PointerSlotHasEscaped(slot))
            resolved = false;
        else
        {
            bool foundStore = false;
            for (const auto& block : *function)
                for (const auto& instruction : block)
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                        store != nullptr
                        && store->getPointerOperand()->stripPointerCasts() == slot)
                    {
                        foundStore = true;
                        if (!CollectNonLocalViewStorageCandidates(store->getValueOperand(), function,
                                active, candidates, depth + 1))
                            resolved = false;
                        if (!resolved || candidates.size() > 8) break;
                    }
            if (!foundStore) resolved = false;
        }
    }
    else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
    {
        for (const auto& incoming : phi->incoming_values())
        {
            if (!CollectNonLocalViewStorageCandidates(incoming.get(), function, active,
                    candidates, depth + 1) || candidates.size() > 8)
            {
                resolved = false;
                break;
            }
        }
    }
    else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
    {
        resolved = CollectNonLocalViewStorageCandidates(select->getTrueValue(), function,
                active, candidates, depth + 1)
            && CollectNonLocalViewStorageCandidates(select->getFalseValue(), function,
                active, candidates, depth + 1)
            && candidates.size() <= 8;
    }
    else if (llvm::isa<llvm::AllocaInst>(value))
        candidates.push_back({ value, {} });
    else
        resolved = false;
    active.erase(value);
    return resolved;
}

static void DeduplicateNonLocalViewStorageCandidates(
        std::vector<NonLocalViewStoragePath>& candidates)
{
    std::vector<NonLocalViewStoragePath> unique;
    for (auto& candidate : candidates)
        if (std::none_of(unique.begin(), unique.end(), [&](const auto& prior) {
                return SameProvenNonLocalViewPath(prior, candidate);
            }))
            unique.push_back(std::move(candidate));
    candidates = std::move(unique);
}

static bool SourceViewFieldRootAndPath(antlr4::tree::ParseTree* source,
        std::string& rootName, std::string& fieldPath)
{
    CFlatParser::MoveExpressionContext* move = nullptr;
    unsigned moveCount = 0;
    auto findMove = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (node != source
            && (RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr
                || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr)) return;
        if (auto* found = RuleAs<CFlatParser::MoveExpressionContext>(node))
        {
            ++moveCount;
            if (moveCount > 1) { move = nullptr; return; }
            move = found;
            return;
        }
        for (auto* child : node->children) self(self, child);
    };
    findMove(findMove, source);
    if (moveCount != 1 || move == nullptr || move->unaryExpression() == nullptr) return false;
    auto* postfix = SolePostfixExpressionShape(move->unaryExpression());
    auto* primary = postfix != nullptr ? postfix->primaryExpression() : nullptr;
    auto* generic = primary != nullptr ? primary->genericIdentifier() : nullptr;
    if (postfix == nullptr || primary == nullptr || primary->children.size() != 1
        || generic == nullptr || generic->genericTypeParameters() != nullptr
        || generic->Identifier() == nullptr)
        return false;
    rootName = generic->Identifier()->getText();
    bool sawArrow = false;
    for (size_t i = 1; i < postfix->children.size();)
    {
        auto* token = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i]);
        if (token == nullptr) return false;
        const size_t tokenType = token->getSymbol()->getType();
        if (tokenType == CFlatParser::Arrow || tokenType == CFlatParser::Dot)
        {
            if (i + 1 >= postfix->children.size()) return false;
            auto* member = RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]);
            if (member == nullptr) return false;
            if (tokenType == CFlatParser::Arrow)
            {
                if (sawArrow || !fieldPath.empty()) return false;
                sawArrow = true;
                fieldPath = member->getText();
            }
            else
            {
                if (!sawArrow) return false;
                fieldPath += "." + member->getText();
            }
            i += 2;
            continue;
        }
        if (tokenType == CFlatParser::LeftBracket)
        {
            if (!sawArrow || i + 2 >= postfix->children.size()) return false;
            auto* expression = RuleAs<CFlatParser::ExpressionContext>(postfix->children[i + 1]);
            auto* close = TreeAs<antlr4::tree::TerminalNode>(postfix->children[i + 2]);
            auto* indexPostfix = SolePostfixExpressionShape(expression);
            auto* indexPrimary = indexPostfix != nullptr
                ? indexPostfix->primaryExpression() : nullptr;
            auto* literal = indexPrimary != nullptr ? indexPrimary->Constant() : nullptr;
            if (indexPostfix == nullptr || close == nullptr
                || close->getSymbol()->getType() != CFlatParser::RightBracket)
                return false;
            bool constantIndex = false;
            if (indexPostfix->children.size() == 1 && indexPrimary != nullptr
                && indexPrimary->children.size() == 1 && literal != nullptr)
            {
                const std::string digits = literal->getText();
                uint64_t index = 0;
                const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), index);
                if (parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size())
                {
                    fieldPath += "[" + std::to_string(index) + "]";
                    constantIndex = true;
                }
            }
            if (!constantIndex) fieldPath += "[*]";
            i += 3;
            continue;
        }
        return false;
    }
    return sawArrow && !fieldPath.empty();
}

static bool CollectSourcePointerRootNames(antlr4::tree::ParseTree* value,
        std::vector<std::string>& names)
{
    if (value == nullptr) return false;
    if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(value))
    {
        if (assignment->assignmentOperator() != nullptr) return false;
        return CollectSourcePointerRootNames(assignment->conditionalExpression(), names);
    }
    if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(value))
    {
        if (conditional->expression() != nullptr && conditional->conditionalExpression() != nullptr)
            return CollectSourcePointerRootNames(conditional->expression(), names)
                && CollectSourcePointerRootNames(conditional->conditionalExpression(), names);
        if (conditional->QuestionQuestion() != nullptr) return false;
    }
    if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(value))
    {
        // This is reached only for a well-typed pointer initializer/store; a bare constant there
        // is a null pointer constant, so it contributes no local root candidate.
        if (primary->Constant() != nullptr || primary->NullPtrConstant() != nullptr) return true;
        return false;
    }
    if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(value))
    {
        if (unary->unaryOperator() != nullptr)
        {
            if (unary->unaryOperator()->getText() != "&") return false;
            const std::string name = SimpleIdentifierExpressionName(unary->castExpression());
            if (name.empty()) return false;
            names.push_back(name);
            return names.size() <= 8;
        }
    }
    auto* rule = TreeAs<antlr4::ParserRuleContext>(value);
    if (rule != nullptr && rule->children.size() == 1)
        return CollectSourcePointerRootNames(rule->children.front(), names);
    return false;
}

// Plain decimal literal text (no leading zero, no suffix) that fits int, or nullopt.
static std::optional<long long> CountedLoopLiteralValue(const std::string& text)
{
    if (text.empty() || text.size() > 10 || (text.size() > 1 && text[0] == '0')) return std::nullopt;
    for (char c : text)
        if (c < '0' || c > '9') return std::nullopt;
    const long long value = std::stoll(text);
    if (value > std::numeric_limits<int>::max()) return std::nullopt;
    return value;
}

// True when a break, continue, return or label starts before token anywhere under root.
static bool JumpOrLabelStartsBefore(antlr4::tree::ParseTree* root, size_t token)
{
    if (root == nullptr) return false;
    if (RuleAs<CFlatParser::JumpStatementContext>(root) != nullptr
        || RuleAs<CFlatParser::LabeledStatementContext>(root) != nullptr)
    {
        auto* ctx = TreeAs<antlr4::ParserRuleContext>(root);
        if (ctx != nullptr && ctx->getStart() != nullptr
            && ctx->getStart()->getTokenIndex() < token)
            return true;
    }
    for (auto* child : root->children)
        if (JumpOrLabelStartsBefore(child, token)) return true;
    return false;
}

// `for (int NAME = N; NAME OP M; NAME++ or NAME += K)` with integer literals, OP one of
// <, <=, != and the first test true for N: the body runs at least once.
static bool CountedForRunsBodyOnce(CFlatParser::IterationStatementContext* loop)
{
    auto* condition = loop->forCondition();
    if (condition == nullptr || condition->forDeclaration() == nullptr
        || condition->assignmentExpression() == nullptr || condition->forExpression() == nullptr)
        return false;
    auto* list = condition->forDeclaration()->initDeclaratorList();
    if (list == nullptr || list->initDeclarator().size() != 1) return false;
    // Only a plain int loop variable holds every accepted literal unchanged.
    if (condition->forDeclaration()->declarationSpecifiers() == nullptr
        || condition->forDeclaration()->declarationSpecifiers()->getText() != "int") return false;
    auto* init = list->initDeclarator(0);
    auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
    if (direct == nullptr || direct->Identifier() == nullptr
        || init->initializer() == nullptr
        || init->initializer()->assignmentExpression() == nullptr)
        return false;
    const std::string name = direct->Identifier()->getText();
    const auto start = CountedLoopLiteralValue(init->initializer()->assignmentExpression()->getText());
    const std::string test = condition->assignmentExpression()->getText();
    const std::string step = condition->forExpression()->getText();
    if (!start.has_value() || test.compare(0, name.size(), name) != 0) return false;
    bool stepOk = step == name + "++";
    if (!stepOk && step.compare(0, name.size() + 2, name + "+=") == 0)
        stepOk = CountedLoopLiteralValue(step.substr(name.size() + 2)).has_value();
    if (!stepOk) return false;
    const std::string rest = test.substr(name.size());
    for (const std::string op : {"<=", "!=", "<"})
    {
        if (rest.compare(0, op.size(), op) != 0) continue;
        const auto bound = CountedLoopLiteralValue(rest.substr(op.size()));
        if (!bound.has_value()) return false;
        if (op == "<=") return *start <= *bound;
        if (op == "!=") return *start != *bound;
        return *start < *bound;
    }
    return false;
}

// True when child is the body of a counted for that runs at least once, and no break,
// continue, return or label starts before node inside that body.
static bool IsRunOnceCountedForBody(CFlatParser::IterationStatementContext* loop,
        antlr4::tree::ParseTree* child, antlr4::tree::ParseTree* node)
{
    if (child == nullptr || child != loop->statement()) return false;
    auto* nodeContext = TreeAs<antlr4::ParserRuleContext>(node);
    if (nodeContext == nullptr || nodeContext->getStart() == nullptr) return false;
    return CountedForRunsBodyOnce(loop)
        && !JumpOrLabelStartsBefore(loop->statement(), nodeContext->getStart()->getTokenIndex());
}

// True when node runs directly in block: no nested block, branch, loop, label, ?:, && or ||
// between them, so every path through block after node passes through node.
// A counted for body that always runs once (see CountedForRunsBodyOnce) does not break this.
static bool IsStraightLineInBlock(antlr4::tree::ParseTree* node,
        CFlatParser::CompoundStatementContext* block)
{
    if (node == nullptr || block == nullptr) return false;
    antlr4::tree::ParseTree* child = nullptr;
    for (auto* parent = node; parent != nullptr; child = parent, parent = parent->parent)
    {
        if (parent == block) return true;
        // A plain nested block runs unconditionally; branch and loop bodies are caught below.
        if (RuleAs<CFlatParser::LambdaExpressionContext>(parent) != nullptr
            || RuleAs<CFlatParser::SelectionStatementContext>(parent) != nullptr
            || RuleAs<CFlatParser::LabeledStatementContext>(parent) != nullptr)
            return false;
        if (auto* loop = RuleAs<CFlatParser::IterationStatementContext>(parent);
            loop != nullptr && !IsRunOnceCountedForBody(loop, child, node))
            return false;
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(parent);
            conditional != nullptr && conditional->children.size() > 1)
            return false;
        if (auto* logicalAnd = RuleAs<CFlatParser::LogicalAndExpressionContext>(parent);
            logicalAnd != nullptr && logicalAnd->children.size() > 1)
            return false;
        if (auto* logicalOr = RuleAs<CFlatParser::LogicalOrExpressionContext>(parent);
            logicalOr != nullptr && logicalOr->children.size() > 1)
            return false;
    }
    return false;
}

// A use inside block (any depth of nested statements) that is not in a lambda body, which
// runs later on its own schedule.
static bool IsNestedInBlockWithoutLambda(antlr4::tree::ParseTree* node,
        CFlatParser::CompoundStatementContext* block)
{
    if (node == nullptr || block == nullptr) return false;
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
    {
        if (parent == block) return true;
        if (RuleAs<CFlatParser::LambdaExpressionContext>(parent) != nullptr) return false;
    }
    return false;
}

static bool IsAncestorOf(const antlr4::tree::ParseTree* ancestor, const antlr4::tree::ParseTree* node)
{
    for (auto* parent = node; parent != nullptr; parent = parent->parent)
        if (parent == ancestor) return true;
    return false;
}

// A store after the use reaches it again only through an enclosing loop that holds both but not
// the declaration (each iteration re-declares the pointer otherwise).
static bool StoreReachesUseThroughLoop(const antlr4::tree::ParseTree* store,
        const antlr4::tree::ParseTree* use, const antlr4::tree::ParseTree* init)
{
    for (auto* loop = store->parent; loop != nullptr; loop = loop->parent)
        if (RuleAs<CFlatParser::IterationStatementContext>(loop) != nullptr
            && IsAncestorOf(loop, use) && !IsAncestorOf(loop, init))
            return true;
    return false;
}

// `q`, `q + 0`, `q - 0`: the value and the candidate roots of q are unchanged.
static bool IsIdentityPointerValue(const std::string& text, const std::string& slotName)
{
    return text == slotName || text == slotName + "+0" || text == slotName + "-0";
}

static antlr4::tree::TerminalNode* FirstIdentifierTerminal(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return nullptr;
    if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        return terminal->getSymbol()->getType() == CFlatParser::Identifier ? terminal : nullptr;
    for (auto* child : node->children)
        if (auto* found = FirstIdentifierTerminal(child)) return found;
    return nullptr;
}

static bool IsMemberNameTerminal(const antlr4::tree::ParseTree* terminal)
{
    for (auto* parent = terminal->parent; parent != nullptr; parent = parent->parent)
    {
        if (RuleAs<CFlatParser::MemberNameTokenContext>(parent) != nullptr) return true;
        if (RuleAs<CFlatParser::CompoundStatementContext>(parent) != nullptr) return false;
    }
    return false;
}

// A declaration is visible in its nearest compound or iteration statement.
static antlr4::tree::ParseTree* DeclarationScopeNode(antlr4::tree::ParseTree* declaration)
{
    for (auto* parent = declaration->parent; parent != nullptr; parent = parent->parent)
        if (RuleAs<CFlatParser::CompoundStatementContext>(parent) != nullptr
            || RuleAs<CFlatParser::IterationStatementContext>(parent) != nullptr)
            return parent;
    return nullptr;
}

// True when the reference names the alias binding: it follows the alias inside the alias scope
// and no other declaration of the name visible at the reference shadows it.
static bool ReferenceSeesAlias(antlr4::tree::TerminalNode* reference,
        CFlatParser::InitDeclaratorContext* alias, antlr4::tree::ParseTree* aliasScope,
        const std::vector<CFlatParser::InitDeclaratorContext*>& sameName)
{
    const size_t referenceToken = static_cast<size_t>(reference->getSymbol()->getTokenIndex());
    const size_t aliasToken = static_cast<size_t>(alias->getStart()->getTokenIndex());
    if (referenceToken <= aliasToken || !IsAncestorOf(aliasScope, reference)) return false;
    for (auto* other : sameName)
    {
        if (other == alias) continue;
        auto* scope = DeclarationScopeNode(other);
        const size_t otherToken = static_cast<size_t>(other->getStart()->getTokenIndex());
        if (scope == nullptr || otherToken >= referenceToken || !IsAncestorOf(scope, reference))
            continue;
        if (scope == aliasScope)
        {
            if (otherToken > aliasToken) return false;
        }
        else if (IsAncestorOf(aliasScope, scope))
            return false;
    }
    return true;
}

// Writes that reach an escaped pointer slot through a local alias `T** x = &slot;`. Accepted only
// for a closed alias: every reference that resolves to the alias is a plain `*x = value;` target,
// no lambda is present, and the alias is not a parameter-shadowing redeclaration.
static std::optional<std::vector<CFlatParser::AssignmentExpressionContext*>> CollectIndirectSlotStores(
        CFlatParser::FunctionDefinitionContext* function, const std::string& slotName)
{
    const std::string addressText = "&" + slotName;
    std::vector<CFlatParser::InitDeclaratorContext*> initDecls;
    std::vector<CFlatParser::InitDeclaratorContext*> aliasDecls;
    std::vector<CFlatParser::AssignmentExpressionContext*> assignments;
    std::vector<CFlatParser::UnaryExpressionContext*> stars;
    std::vector<antlr4::tree::TerminalNode*> identifiers;
    std::set<const antlr4::tree::ParseTree*> declIdentifiers;
    size_t addressCount = 0;
    bool hasLambda = false;
    auto walk = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (auto* terminal = TreeAs<antlr4::tree::TerminalNode>(node))
        {
            if (terminal->getSymbol()->getType() == CFlatParser::Identifier)
                identifiers.push_back(terminal);
            return;
        }
        if (RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr) hasLambda = true;
        if (auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(node))
        {
            initDecls.push_back(init);
            auto* declarator = init->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            if (direct != nullptr && direct->Identifier() != nullptr)
                declIdentifiers.insert(direct->Identifier());
            auto* initializer = init->initializer();
            if (direct != nullptr && direct->Identifier() != nullptr && initializer != nullptr
                && initializer->assignmentExpression() != nullptr
                && initializer->assignmentExpression()->getText() == addressText)
                aliasDecls.push_back(init);
        }
        if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
            assignments.push_back(assignment);
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node))
        {
            const std::string text = unary->getText();
            if (text == addressText) ++addressCount;
            if (!text.empty() && text[0] == '*') stars.push_back(unary);
        }
        for (auto* child : node->children) self(self, child);
    };
    walk(walk, function);
    if (hasLambda || aliasDecls.empty() || addressCount != aliasDecls.size()) return std::nullopt;

    // A declaration copying an alias (`T** y = x;`) is an alias too. Its initializer reference is
    // the copy itself, so it does not count as a use of x.
    std::set<const antlr4::tree::ParseTree*> copyTerminals;
    std::set<std::string> aliasNames;
    for (auto* alias : aliasDecls)
        aliasNames.insert(alias->declarator()->directDeclarator()->Identifier()->getText());
    for (bool grown = true; grown;)
    {
        grown = false;
        for (auto* init : initDecls)
        {
            auto* direct = init->declarator() != nullptr ? init->declarator()->directDeclarator() : nullptr;
            auto* initializer = init->initializer();
            if (direct == nullptr || direct->Identifier() == nullptr || initializer == nullptr
                || initializer->assignmentExpression() == nullptr) continue;
            const std::string name = direct->Identifier()->getText();
            auto* copied = FirstIdentifierTerminal(initializer->assignmentExpression());
            if (copied == nullptr || aliasNames.count(copied->getText()) == 0
                || aliasNames.count(name) != 0
                || initializer->assignmentExpression()->getText() != copied->getText()) continue;
            // The copied name must resolve to an alias binding, not a same-named shadow.
            bool seesAlias = false;
            for (auto* alias : aliasDecls)
            {
                const std::string aliasName = alias->declarator()->directDeclarator()->Identifier()->getText();
                if (aliasName != copied->getText()) continue;
                std::vector<CFlatParser::InitDeclaratorContext*> sameName;
                for (auto* decl : initDecls)
                    if (decl->declarator()->directDeclarator()->Identifier()->getText() == aliasName)
                        sameName.push_back(decl);
                auto* scope = DeclarationScopeNode(alias);
                if (scope != nullptr && ReferenceSeesAlias(copied, alias, scope, sameName))
                    seesAlias = true;
            }
            if (!seesAlias) continue;
            aliasDecls.push_back(init);
            aliasNames.insert(name);
            copyTerminals.insert(copied);
            grown = true;
        }
    }

    std::vector<CFlatParser::AssignmentExpressionContext*> aliasStores;
    for (auto* alias : aliasDecls)
    {
        const std::string name = alias->declarator()->directDeclarator()->Identifier()->getText();
        auto* scope = DeclarationScopeNode(alias);
        if (RuleAs<CFlatParser::CompoundStatementContext>(scope) == nullptr) return std::nullopt;
        if (scope == function->compoundStatement())
            for (auto* terminal : identifiers)
                if (terminal->getText() == name && !IsAncestorOf(function->compoundStatement(), terminal))
                    return std::nullopt;
        std::vector<CFlatParser::InitDeclaratorContext*> sameName;
        for (auto* decl : initDecls)
            if (decl->declarator()->directDeclarator()->Identifier()->getText() == name)
                sameName.push_back(decl);
        auto resolves = [&](antlr4::tree::TerminalNode* terminal) {
            return terminal->getText() == name && declIdentifiers.count(terminal) == 0
                && copyTerminals.count(terminal) == 0 && !IsMemberNameTerminal(terminal)
                && ReferenceSeesAlias(terminal, alias, scope, sameName);
        };
        size_t references = 0;
        for (auto* terminal : identifiers)
            if (resolves(terminal)) ++references;
        size_t resolvedStars = 0;
        for (auto* star : stars)
        {
            auto* terminal = FirstIdentifierTerminal(star);
            if (star->getText() == "*" + name && terminal != nullptr && resolves(terminal))
                ++resolvedStars;
        }
        std::vector<CFlatParser::AssignmentExpressionContext*> plain;
        for (auto* assignment : assignments)
        {
            if (assignment->unaryExpression() == nullptr) continue;
            auto* terminal = FirstIdentifierTerminal(assignment->unaryExpression());
            if (assignment->unaryExpression()->getText() != "*" + name
                || terminal == nullptr || !resolves(terminal)) continue;
            if (assignment->assignmentOperator() == nullptr
                || assignment->assignmentOperator()->getText() != "=") return std::nullopt;
            plain.push_back(assignment);
        }
        if (resolvedStars != plain.size() || references != plain.size()) return std::nullopt;
        aliasStores.insert(aliasStores.end(), plain.begin(), plain.end());
    }
    return aliasStores;
}

static std::optional<std::vector<const llvm::Value*>> CollectSourcePointerRootCandidates(
        const LLVMBackend* compiler, const LLVMBackend::NamedVariable& arg,
        const std::string& rootName)
{
    if (compiler == nullptr || rootName.empty() || arg.SourceExpressionContext == nullptr)
        return std::nullopt;
    const auto rootRef = compiler->FindVariableStorageForViewAnalysis(rootName);
    const auto* pointerSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(rootRef.Storage);
    if (pointerSlot == nullptr || !pointerSlot->getAllocatedType()->isPointerTy())
        return std::nullopt;
    const bool slotEscaped = PointerSlotHasEscaped(pointerSlot);

    auto* function = RuleAs<CFlatParser::FunctionDefinitionContext>(
        arg.SourceExpressionContext);
    for (auto* parent = arg.SourceExpressionContext->parent;
         function == nullptr && parent != nullptr; parent = parent->parent)
        function = RuleAs<CFlatParser::FunctionDefinitionContext>(parent);
    if (function == nullptr || function->compoundStatement() == nullptr) return std::nullopt;
    const size_t useToken = static_cast<size_t>(arg.SourceExpressionContext->getStart()->getTokenIndex());
    std::vector<CFlatParser::InitDeclaratorContext*> declarations;
    std::vector<CFlatParser::AssignmentExpressionContext*> stores;
    std::vector<size_t> labelTokens;
    bool unsafeStore = false;
    auto scan = [&](auto&& self, antlr4::tree::ParseTree* node) -> void {
        if (node == nullptr) return;
        if (node != function->compoundStatement()
            && (RuleAs<CFlatParser::LambdaExpressionContext>(node) != nullptr
                || RuleAs<CFlatParser::FunctionDefinitionContext>(node) != nullptr)) return;
        if (auto* label = RuleAs<CFlatParser::LabeledStatementContext>(node))
            labelTokens.push_back(static_cast<size_t>(label->getStart()->getTokenIndex()));
        if (auto* init = RuleAs<CFlatParser::InitDeclaratorContext>(node))
        {
            auto* declarator = init->declarator();
            auto* direct = declarator != nullptr ? declarator->directDeclarator() : nullptr;
            if (direct != nullptr && direct->Identifier() != nullptr
                && direct->Identifier()->getText() == rootName)
                declarations.push_back(init);
        }
        if (auto* assignment = RuleAs<CFlatParser::AssignmentExpressionContext>(node))
        {
            if (assignment->unaryExpression() != nullptr
                && SimpleIdentifierExpressionName(assignment->unaryExpression()) == rootName
                && assignment->assignmentOperator() != nullptr)
            {
                if (assignment->assignmentOperator()->getText() != "=") unsafeStore = true;
                stores.push_back(assignment);
            }
        }
        for (auto* child : node->children) self(self, child);
    };
    scan(scan, function->compoundStatement());
    if (slotEscaped)
    {
        auto aliasStores = CollectIndirectSlotStores(function, rootName);
        if (!aliasStores.has_value()) return std::nullopt;
        stores.insert(stores.end(), aliasStores->begin(), aliasStores->end());
        std::sort(stores.begin(), stores.end(), [](auto* left, auto* right) {
            return left->getStart()->getTokenIndex() < right->getStart()->getTokenIndex();
        });
    }
    // An identity store (`q = q + 0`) keeps the value, so it is not a candidate source.
    stores.erase(std::remove_if(stores.begin(), stores.end(), [&](auto* store) {
        return store->assignmentExpression() != nullptr
            && IsIdentityPointerValue(store->assignmentExpression()->getText(), rootName);
    }), stores.end());
    if (unsafeStore || declarations.size() != 1) return std::nullopt;
    auto* init = declarations.front();
    if (static_cast<size_t>(init->getStart()->getTokenIndex()) >= useToken) return std::nullopt;
    for (auto* store : stores)
        if (static_cast<size_t>(store->getStart()->getTokenIndex()) > useToken
            && StoreReachesUseThroughLoop(store, arg.SourceExpressionContext, init))
            return std::nullopt;
    auto* declaration = RuleAs<CFlatParser::DeclarationContext>(init->parent);
    for (auto* parent = init->parent; declaration == nullptr && parent != nullptr;
         parent = parent->parent)
        declaration = RuleAs<CFlatParser::DeclarationContext>(parent);
    auto* specs = declaration != nullptr ? declaration->declarationSpecifiers() : nullptr;
    bool pointerType = false;
    if (specs != nullptr)
        for (auto* spec : specs->declarationSpecifier())
            pointerType = pointerType || (spec->typeSpecifier() != nullptr && spec->pointer() != nullptr);
    auto* initializer = init->initializer();
    if (!pointerType || initializer == nullptr || initializer->assignmentExpression() == nullptr)
        return std::nullopt;

    // The declaring block is the nearest compound statement above the declaration. The last
    // store must run unconditionally in it, and no label may sit between init and use (a case
    // label could be jumped to past the store).
    CFlatParser::CompoundStatementContext* declBlock = nullptr;
    for (auto* parent = init->parent; declBlock == nullptr && parent != nullptr; parent = parent->parent)
        declBlock = RuleAs<CFlatParser::CompoundStatementContext>(parent);
    const size_t initToken = static_cast<size_t>(init->getStart()->getTokenIndex());
    const bool labelBetween = std::any_of(labelTokens.begin(), labelTokens.end(),
        [&](size_t token) { return token > initToken && token < useToken; });
    // Stores after the use cannot reach it (checked above), so the last store is the last one
    // textually before it. A store textually before the declaration writes another variable.
    CFlatParser::AssignmentExpressionContext* lastStore = nullptr;
    for (auto* store : stores)
        if (static_cast<size_t>(store->getStart()->getTokenIndex()) < useToken) lastStore = store;
    const bool storeAfterInit = lastStore != nullptr
        && static_cast<size_t>(lastStore->getStart()->getTokenIndex()) > initToken;
    const bool lastStoreDominatesUse = !labelBetween
        && IsStraightLineInBlock(init, declBlock)
        && IsNestedInBlockWithoutLambda(arg.SourceExpressionContext, declBlock)
        && (!storeAfterInit || IsStraightLineInBlock(lastStore, declBlock));

    std::vector<std::string> rootNames;
    auto appendRoots = [&](antlr4::tree::ParseTree* source) {
        if (!CollectSourcePointerRootNames(source, rootNames)) return false;
        return rootNames.size() <= 8;
    };
    if (lastStoreDominatesUse)
    {
        if (!appendRoots(storeAfterInit
                ? lastStore->assignmentExpression()
                : initializer->assignmentExpression()))
            return std::nullopt;
    }
    else
    {
        if (!appendRoots(initializer->assignmentExpression())) return std::nullopt;
        for (auto* store : stores)
            if (!appendRoots(store->assignmentExpression())) return std::nullopt;
    }

    std::vector<const llvm::Value*> roots;
    for (const auto& name : rootNames)
    {
        const auto candidateRef = compiler->FindVariableStorageForViewAnalysis(name);
        const auto* candidate = llvm::dyn_cast_or_null<llvm::AllocaInst>(candidateRef.Storage);
        if (candidate == nullptr || !candidate->getAllocatedType()->isStructTy())
            return std::nullopt;
        if (std::find(roots.begin(), roots.end(), candidate) == roots.end())
            roots.push_back(candidate);
    }
    return roots;
}

static bool SameProvenNonLocalViewPath(const NonLocalViewStoragePath& left,
        const NonLocalViewStoragePath& right)
{
    if (left.Root != right.Root || left.Indices.size() != right.Indices.size()) return false;
    for (size_t i = 0; i < left.Indices.size(); ++i)
    {
        if (left.Indices[i] == right.Indices[i]) continue;
        const auto* leftConstant = llvm::dyn_cast<llvm::ConstantInt>(left.Indices[i]);
        const auto* rightConstant = llvm::dyn_cast<llvm::ConstantInt>(right.Indices[i]);
        if (leftConstant == nullptr || rightConstant == nullptr
            || leftConstant->getValue() != rightConstant->getValue()) return false;
    }
    return true;
}

static bool NormalizeNonLocalViewStorage(const llvm::Value* value,
        const llvm::Function* function, std::unordered_set<const llvm::Value*>& active,
        NonLocalViewStoragePath& path, unsigned depth = 0)
{
    if (value == nullptr || depth > 32) return false;
    value = value->stripPointerCasts();
    if (!active.insert(value).second)
    {
        path.Root = value;
        path.Indices.clear();
        return true;
    }
    bool resolved = true;
    if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
    {
        resolved = NormalizeNonLocalViewStorage(gep->getPointerOperand(), function,
            active, path, depth + 1);
        if (resolved)
            for (auto index = gep->idx_begin(); index != gep->idx_end(); ++index)
                path.Indices.push_back(index->get());
    }
    else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
    {
        const llvm::Value* slot = load->getPointerOperand()->stripPointerCasts();
        const auto* localPointer = llvm::dyn_cast<llvm::AllocaInst>(slot);
        if (function != nullptr && localPointer != nullptr
            && localPointer->getAllocatedType()->isPointerTy()
            && !PointerSlotHasEscaped(localPointer))
        {
            bool foundStore = false;
            bool everyStoreAgrees = true;
            NonLocalViewStoragePath storedPath;
            for (const auto& block : *function)
                for (const auto& instruction : block)
                    if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                        store != nullptr && store->getPointerOperand()->stripPointerCasts() == slot)
                    {
                        NonLocalViewStoragePath candidate;
                        std::unordered_set<const llvm::Value*> nestedActive = active;
                        if (!NormalizeNonLocalViewStorage(store->getValueOperand(), function,
                                nestedActive, candidate, depth + 1))
                        {
                            everyStoreAgrees = false;
                            break;
                        }
                        if (!foundStore) storedPath = std::move(candidate);
                        else if (!SameProvenNonLocalViewPath(storedPath, candidate))
                            everyStoreAgrees = false;
                        foundStore = true;
                    }
            if (foundStore && everyStoreAgrees) path = std::move(storedPath);
            else
            {
                path.Root = slot;
                path.Indices.clear();
            }
        }
        else
            resolved = NormalizeNonLocalViewStorage(slot, function, active, path, depth + 1);
    }
    else
        path.Root = value;
    active.erase(value);
    return resolved;
}

bool LLVMBackend::SameNonLocalViewStorage(const llvm::Value* left,
        const llvm::Value* right) const
{
        if (left == right) return true;
        if (left == nullptr || right == nullptr) return false;
        const llvm::Function* function = builder != nullptr && builder->GetInsertBlock() != nullptr
            ? builder->GetInsertBlock()->getParent() : currentFunction;
        NonLocalViewStoragePath leftPath;
        NonLocalViewStoragePath rightPath;
        std::unordered_set<const llvm::Value*> leftActive;
        std::unordered_set<const llvm::Value*> rightActive;
        if (!NormalizeNonLocalViewStorage(left, function, leftActive, leftPath)
            || !NormalizeNonLocalViewStorage(right, function, rightActive, rightPath))
            return false;
        if (leftPath.Root != rightPath.Root
            || leftPath.Indices.size() != rightPath.Indices.size())
            return false;
        for (size_t i = 0; i < leftPath.Indices.size(); ++i)
        {
            const auto* leftIndex = leftPath.Indices[i];
            const auto* rightIndex = rightPath.Indices[i];
            if (leftIndex == rightIndex) continue;
            const auto* leftConstant = llvm::dyn_cast<llvm::ConstantInt>(leftIndex);
            const auto* rightConstant = llvm::dyn_cast<llvm::ConstantInt>(rightIndex);
            if (leftConstant != nullptr && rightConstant != nullptr
                && leftConstant->getValue() != rightConstant->getValue())
                return false;
        }
        return true;
}

void LLVMBackend::DisarmNonLocalViewFieldsForEscape(const llvm::Value* storage,
                                                     bool includeDescendants,
                                                     NonLocalViewOwnsRead* captured)
{
        if (storage == nullptr || builder == nullptr || !IsInsertBlockLive()) return;
        struct StoragePath
        {
            const llvm::Value* Root = nullptr;
            std::vector<const llvm::Value*> Indices;
        };
        auto normalize = [](const llvm::Value* value) {
            StoragePath path;
            while (value != nullptr)
            {
                value = value->stripPointerCasts();
                if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                {
                    value = load->getPointerOperand();
                    continue;
                }
                if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(value))
                {
                    std::vector<const llvm::Value*> segment;
                    for (auto index = gep->idx_begin(); index != gep->idx_end(); ++index)
                        segment.push_back(*index);
                    path.Indices.insert(path.Indices.begin(), segment.begin(), segment.end());
                    value = gep->getPointerOperand();
                    continue;
                }
                break;
            }
            path.Root = value != nullptr ? value->stripPointerCasts() : value;
            return path;
        };
        const StoragePath escapePath = normalize(storage);
        auto* function = builder->GetInsertBlock()->getParent();
        for (auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function || state.RootStorage != escapePath.Root) continue;
            const StoragePath fieldPath = normalize(state.Storage);
            if (fieldPath.Indices.size() < escapePath.Indices.size()
                || (!includeDescendants && fieldPath.Indices.size() != escapePath.Indices.size()))
                continue;
            bool matches = true;
            for (size_t i = 0; i < escapePath.Indices.size(); ++i)
            {
                const auto* escapeIndex = escapePath.Indices[i];
                const auto* fieldIndex = fieldPath.Indices[i];
                if (escapeIndex == fieldIndex) continue;
                const auto* escapeConstant = llvm::dyn_cast<llvm::ConstantInt>(escapeIndex);
                const auto* fieldConstant = llvm::dyn_cast<llvm::ConstantInt>(fieldIndex);
                if (escapeConstant != nullptr && fieldConstant != nullptr
                    && escapeConstant->getValue() != fieldConstant->getValue())
                {
                    matches = false;
                    break;
                }
            }
            if (!matches) continue;
            // The first matching field state is the captured one; later states only disarm.
            if (captured != nullptr && captured->Owns == nullptr && state.OwnFlag != nullptr)
            {
                captured->Owns = builder->CreateLoad(builder->getInt1Ty(), state.OwnFlag,
                    "move.field.owns");
                if (state.RawArrayLengthStorage != nullptr)
                    captured->Count = builder->CreateLoad(builder->getInt64Ty(),
                        state.RawArrayLengthStorage, "move.field.count");
            }
            if (state.OwnFlag != nullptr)
                builder->CreateStore(builder->getInt1(false), state.OwnFlag);
            if (state.RawArrayLengthStorage != nullptr)
                builder->CreateStore(builder->getInt64(-1), state.RawArrayLengthStorage);
        }
}

llvm::Value* LLVMBackend::RecomputeNonLocalViewFieldStorage(
        const NonLocalViewOwnershipState& state)
{
        if (state.RootStorage == nullptr || builder == nullptr) return nullptr;
        llvm::Value* storage = state.RootStorage;
        for (const auto& step : state.AddressPath)
        {
            if (step.IsLoad)
            {
                if (step.LoadType == nullptr) return nullptr;
                storage = builder->CreateLoad(step.LoadType, storage, "field.view.ptr");
                continue;
            }
            if (step.SourceType == nullptr) return nullptr;
            std::vector<llvm::Value*> indices;
            indices.reserve(step.Indices.size());
            for (auto* index : step.Indices)
            {
                if (auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(index))
                    indices.push_back(builder->CreateLoad(slot->getAllocatedType(), slot,
                                                          "field.view.index"));
                else
                    indices.push_back(index);
            }
            storage = builder->CreateGEP(step.SourceType, storage, indices, "field.view.addr");
        }
        return storage;
}

// Two element-path keys ("root|path") alias when the roots and paths match, or a dynamic index
// ('*') on either side names the same leaf field: a dynamic element may be any element.
static bool NonLocalPathKeysAlias(const std::string& left, const std::string& right)
{
        const size_t leftBar = left.find('|');
        const size_t rightBar = right.find('|');
        if (leftBar == std::string::npos || rightBar == std::string::npos) return false;
        if (left.compare(0, leftBar, right, 0, rightBar) != 0) return false;
        const std::string leftPath = left.substr(leftBar + 1);
        const std::string rightPath = right.substr(rightBar + 1);
        if (leftPath == rightPath) return true;
        if (leftPath.empty() || rightPath.empty()
            || (leftPath[0] != '*' && rightPath[0] != '*')) return false;
        auto leaf = [](const std::string& path) {
            const size_t dot = path.rfind('.');
            return dot == std::string::npos ? path : path.substr(dot + 1);
        };
        return leaf(leftPath) == leaf(rightPath);
}

std::string LLVMBackend::NonLocalElementPathKey(const NamedVariable& nv) const
{
        // Only element-field paths need a name key; every other slot matches by storage.
        if (nv.FieldName.empty() || nv.FieldPathRoot.empty()) return {};
        if (!nv.MovePathHasDynamicIndex && nv.MovePathKey.find('[') == std::string::npos)
            return {};
        // Key the root by its resolved binding: same-named locals in nested scopes are distinct.
    const llvm::Value* rootStorage = FindVariableStorage(nv.FieldPathRoot).Storage;
    const auto* function = builder != nullptr && builder->GetInsertBlock() != nullptr
        ? builder->GetInsertBlock()->getParent() : currentFunction;
    const auto* pointerSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(rootStorage);
    if (function != nullptr && pointerSlot != nullptr && !PointerSlotHasEscaped(pointerSlot)
        && pointerSlot->getAllocatedType()->isPointerTy())
    {
        const llvm::Value* resolvedRoot = nullptr;
        bool foundStore = false;
        bool everyStoreAgrees = true;
        for (const auto& block : *function)
            for (const auto& instruction : block)
                if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                    store != nullptr
                    && store->getPointerOperand()->stripPointerCasts() == pointerSlot)
                {
                    NonLocalViewStoragePath target;
                    std::unordered_set<const llvm::Value*> active;
                    if (!NormalizeNonLocalViewStorage(store->getValueOperand(), function,
                            active, target)
                        || !llvm::isa_and_nonnull<llvm::AllocaInst>(target.Root))
                    {
                        everyStoreAgrees = false;
                        break;
                    }
                    for (const auto* index : target.Indices)
                    {
                        const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(index);
                        if (constant == nullptr || !constant->isZero())
                            everyStoreAgrees = false;
                    }
                    if (!everyStoreAgrees) break;
                    if (resolvedRoot == nullptr) resolvedRoot = target.Root;
                    else if (resolvedRoot != target.Root) everyStoreAgrees = false;
                    foundStore = true;
                }
        if (foundStore && everyStoreAgrees) rootStorage = resolvedRoot;
    }
        const std::string root = rootStorage != nullptr
            ? std::to_string(reinterpret_cast<uintptr_t>(rootStorage))
            : "name:" + nv.FieldPathRoot;
        if (nv.MovePathHasDynamicIndex)
            return root + "|*." + nv.FieldName;
        return root + "|" + nv.MovePathKey;
}

void LLVMBackend::TrackNonLocalViewAssignment(llvm::Value* storage, llvm::Value* value,
        const llvm::Value* sourceStorage, bool sourceTransfersOwnership,
        const std::string& pathKey, bool sourceKnownBorrowed,
        const NamedVariable* destination, const NamedVariable* source)
{
        if (storage == nullptr || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return;
        if (sourceStorage != nullptr && SameNonLocalViewStorage(storage, sourceStorage))
            return;
        bool mayBeBorrowed = !sourceTransfersOwnership;
        if (const auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
            constant != nullptr && constant->isNullValue())
            mayBeBorrowed = false;
        // A tracked borrowed source is proof; the moved value's raw flags must not override it.
        else if (sourceKnownBorrowed)
            mayBeBorrowed = true;
        else if (sourceTransfersOwnership)
        {
            if (const auto* raw = FindRawArrayResult(value))
            {
                if (raw->Owns) mayBeBorrowed = false;
                // A tracked move source proves the transfer; a moved global's raw flags read as not
                // owned. A mixed join (no tracked source) keeps the raw borrowed signal.
                else if (sourceStorage != nullptr) mayBeBorrowed = false;
                else if (const auto* owns = llvm::dyn_cast_or_null<llvm::ConstantInt>(raw->RuntimeOwns))
                    mayBeBorrowed = owns->isZero();
                else mayBeBorrowed = true;
            }
        }
        llvm::Function* function = builder->GetInsertBlock()->getParent();
        auto stateIt = std::ranges::find_if(nonLocalViewOwnershipStates_, [&](const auto& state) {
            return state.Function == function && SameNonLocalViewStorage(state.Storage, storage);
        });
        if (stateIt == nonLocalViewOwnershipStates_.end())
        {
            nonLocalViewOwnershipStates_.push_back({ storage, function, mayBeBorrowed, pathKey });
            stateIt = std::prev(nonLocalViewOwnershipStates_.end());
        }
        stateIt->MayBeBorrowed = mayBeBorrowed;

        if (destination == nullptr || !destination->TypeAndValue.IsArrayView
            || destination->FieldPathRoot.empty()) return;
        const auto rootRef = FindVariableStorage(destination->FieldPathRoot);
        const llvm::Value* rootStorage = rootRef.Storage;
        auto* root = rootStorage != nullptr
            ? FindStackVariableByStorage(rootStorage) : nullptr;
        if (root == nullptr || root->BaseType == nullptr || !root->BaseType->isStructTy()
            || !llvm::isa<llvm::AllocaInst>(root->Storage)) return;

        stateIt->RootStorage = root->Storage;
        stateIt->FieldMovePath = FieldMoveKey(*destination);
        stateIt->FieldType = destination->TypeAndValue;
        stateIt->BaseType = destination->BaseType;
        std::vector<NonLocalViewAddressStep> sourceAddressPath;
        const llvm::Value* pathValue = storage->stripPointerCasts();
        bool completeAddressPath = true;
        while (pathValue != root->Storage)
        {
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(pathValue))
            {
                NonLocalViewAddressStep step;
                step.SourceType = gep->getSourceElementType();
                for (auto index = gep->idx_begin(); index != gep->idx_end(); ++index)
                    step.Indices.push_back(index->get());
                sourceAddressPath.push_back(std::move(step));
                pathValue = gep->getPointerOperand()->stripPointerCasts();
            }
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(pathValue))
            {
                NonLocalViewAddressStep step;
                step.IsLoad = true;
                step.LoadType = load->getType();
                sourceAddressPath.push_back(std::move(step));
                pathValue = load->getPointerOperand()->stripPointerCasts();
            }
            else
            {
                completeAddressPath = false;
                break;
            }
        }
        if (completeAddressPath)
        {
            std::ranges::reverse(sourceAddressPath);
            if (stateIt->AddressPath.size() != sourceAddressPath.size())
                stateIt->AddressPath.clear();
            if (stateIt->AddressPath.empty())
            {
                stateIt->AddressPath = sourceAddressPath;
                for (auto& step : stateIt->AddressPath)
                    if (!step.IsLoad)
                        for (auto& index : step.Indices)
                            if (!llvm::isa<llvm::Constant>(index))
                            {
                                auto* indexStorage = AllocaAtEntry(index->getType(), nullptr,
                                                                   "field.view.path.index");
                                builder->CreateStore(index, indexStorage);
                                index = indexStorage;
                            }
            }
            else
            {
                for (size_t i = 0; i < sourceAddressPath.size(); ++i)
                {
                    if (sourceAddressPath[i].IsLoad || stateIt->AddressPath[i].IsLoad) continue;
                    auto& storedIndices = stateIt->AddressPath[i].Indices;
                    const auto& currentIndices = sourceAddressPath[i].Indices;
                    if (storedIndices.size() != currentIndices.size()) continue;
                    for (size_t j = 0; j < storedIndices.size(); ++j)
                        if (llvm::isa<llvm::AllocaInst>(storedIndices[j]))
                            builder->CreateStore(currentIndices[j], storedIndices[j]);
                }
            }
        }
        if (stateIt->OwnFlag == nullptr)
        {
            stateIt->OwnFlag = AllocaAtEntry(builder->getInt1Ty(), nullptr, "field.view.owns");
            stateIt->RawArrayLengthStorage = AllocaAtEntry(
                builder->getInt64Ty(), nullptr, "field.view.raw_array_count");
            llvm::IRBuilderBase::InsertPointGuard guard(*builder);
            auto* lastAlloca = stateIt->OwnFlag->comesBefore(stateIt->RawArrayLengthStorage)
                ? stateIt->RawArrayLengthStorage : stateIt->OwnFlag;
            builder->SetInsertPoint(lastAlloca->getParent(),
                                    std::next(lastAlloca->getIterator()));
            builder->CreateStore(builder->getInt1(false), stateIt->OwnFlag);
            builder->CreateStore(builder->getInt64(-1), stateIt->RawArrayLengthStorage);
        }

        llvm::Value* owns = builder->getInt1(false);
        llvm::Value* count = builder->getInt64(-1);
        llvm::Value* refCount = nullptr;
        uint64_t allocAlignment = 0;
        if (const auto* raw = FindRawArrayResult(value))
        {
            if (sourceTransfersOwnership)
            {
                owns = raw->RuntimeOwns != nullptr
                    ? raw->RuntimeOwns : builder->getInt1(raw->Owns);
                if (raw->Count != nullptr) count = Upconvert(raw->Count, builder->getInt64Ty());
                allocAlignment = raw->AllocAlign;
            }
        }
        else if (sourceTransfersOwnership && sourceStorage != nullptr)
        {
            auto sourceField = std::ranges::find_if(nonLocalViewOwnershipStates_, [&](const auto& state) {
                return state.Function == function && state.Storage != storage
                    && SameNonLocalViewStorage(state.Storage, sourceStorage)
                    && state.OwnFlag != nullptr;
            });
            if (sourceField != nonLocalViewOwnershipStates_.end())
            {
                owns = builder->CreateLoad(builder->getInt1Ty(), sourceField->OwnFlag);
                count = builder->CreateLoad(builder->getInt64Ty(), sourceField->RawArrayLengthStorage);
                refCount = sourceField->RefCountStorage;
                allocAlignment = sourceField->AllocAlignment;
                builder->CreateStore(builder->getInt1(false), sourceField->OwnFlag);
            }
        }
        if (source != nullptr && source->Storage != nullptr)
        {
            if (const auto* live = FindVariableByStorage(source->Storage))
            {
                if (sourceTransfersOwnership && live->RarePtrs.get().RefCountStorage != nullptr)
                {
                    owns = builder->getInt1(true);
                    refCount = live->RarePtrs.get().RefCountStorage;
                }
                if (sourceTransfersOwnership && live->RawArrayLengthStorage != nullptr)
                    count = LoadRawArrayLength(*live);
                if (sourceTransfersOwnership) allocAlignment = live->AllocAlignment;
            }
        }
        stateIt->RefCountStorage = refCount;
        stateIt->AllocAlignment = allocAlignment;
        builder->CreateStore(owns, stateIt->OwnFlag);
        builder->CreateStore(count, stateIt->RawArrayLengthStorage);
}

std::optional<bool> LLVMBackend::NonLocalViewMayBeBorrowed(const llvm::Value* storage,
        const std::string& pathKey) const
{
        if ((storage == nullptr && pathKey.empty())
            || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return std::nullopt;
        const auto* function = builder->GetInsertBlock()->getParent();
        std::vector<NonLocalViewStoragePath> candidates;
        std::unordered_set<const llvm::Value*> active;
        const bool provenCandidates = storage != nullptr
            && CollectNonLocalViewStorageCandidates(storage, function, active, candidates);
        if (provenCandidates) DeduplicateNonLocalViewStorageCandidates(candidates);
        // A dynamic index may name any aliased element: every candidate counts, and one
        // may-borrowed candidate outweighs any number of owned ones.
        std::optional<bool> result;
        for (const auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function) continue;
            bool sameSlot = storage != nullptr && SameNonLocalViewStorage(state.Storage, storage);
            if (!sameSlot && provenCandidates)
            {
                NonLocalViewStoragePath statePath;
                std::unordered_set<const llvm::Value*> stateActive;
                if (NormalizeNonLocalViewStorage(state.Storage, function, stateActive, statePath))
                    sameSlot = std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
                        return SameProvenNonLocalViewPath(candidate, statePath);
                    });
            }
            const bool samePath = !pathKey.empty() && !state.PathKey.empty()
                && NonLocalPathKeysAlias(state.PathKey, pathKey);
            if (!sameSlot && !samePath) continue;
            if (state.MayBeBorrowed) return true;
            result = false;
        }
        return result;
}

std::optional<bool> LLVMBackend::NonLocalViewFieldMayBeBorrowed(
        const llvm::Value* rootStorage, const std::string& fieldPath) const
{
        if (rootStorage == nullptr || fieldPath.empty()
            || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return std::nullopt;
        const auto* function = builder->GetInsertBlock()->getParent();
        std::vector<NonLocalViewStoragePath> roots;
        std::unordered_set<const llvm::Value*> active;
        if (!CollectNonLocalViewStorageCandidates(rootStorage, function, active, roots))
            return std::nullopt;
        DeduplicateNonLocalViewStorageCandidates(roots);
        if (roots.empty() || std::any_of(roots.begin(), roots.end(), [](const auto& root) {
                return root.Root == nullptr || !root.Indices.empty()
                    || !llvm::isa<llvm::AllocaInst>(root.Root);
            })) return std::nullopt;
        std::optional<bool> result;
        for (const auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function
                || !NonLocalFieldPathMatches(fieldPath, state.FieldMovePath)
                || std::none_of(roots.begin(), roots.end(), [&](const auto& root) {
                    return state.RootStorage == root.Root;
                }))
                continue;
            if (state.MayBeBorrowed) return true;
            result = false;
        }
        return result;
}

std::optional<bool> LLVMBackend::NonLocalViewFieldCandidatesMayBeBorrowed(
        const std::vector<const llvm::Value*>& rootStorages,
        const std::string& fieldPath) const
{
        if (rootStorages.empty() || fieldPath.empty()
            || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return std::nullopt;
        const auto* function = builder->GetInsertBlock()->getParent();
        std::optional<bool> result;
        for (const auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function
                || !NonLocalFieldPathMatches(fieldPath, state.FieldMovePath)
                || std::find(rootStorages.begin(), rootStorages.end(), state.RootStorage)
                    == rootStorages.end())
                continue;
            if (state.MayBeBorrowed) return true;
            result = false;
        }
        return result;
}

std::optional<bool> LLVMBackend::NonLocalViewFieldAnyRootMayBeBorrowed(
        const std::string& fieldPath) const
{
        if (fieldPath.empty() || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return std::nullopt;
        const auto* function = builder->GetInsertBlock()->getParent();
        std::optional<bool> result;
        for (const auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function
                || !NonLocalFieldPathMatches(fieldPath, state.FieldMovePath))
                continue;
            if (state.MayBeBorrowed) return true;
            result = false;
        }
        return result;
}

std::optional<bool> LLVMBackend::NonLocalViewFieldStorageMayBeBorrowed(
        const llvm::Value* fieldStorage, const std::string& fieldPath) const
{
        if (fieldStorage == nullptr || fieldPath.empty()
            || builder == nullptr || builder->GetInsertBlock() == nullptr)
            return std::nullopt;
        const auto* function = builder->GetInsertBlock()->getParent();
        std::vector<NonLocalViewStoragePath> fieldAddressPaths;
        std::unordered_set<const llvm::Value*> active;
        if (!CollectNonLocalViewStorageCandidates(fieldStorage, function, active, fieldAddressPaths))
            return std::nullopt;
        DeduplicateNonLocalViewStorageCandidates(fieldAddressPaths);
        if (fieldAddressPaths.empty() || std::any_of(fieldAddressPaths.begin(), fieldAddressPaths.end(),
                [](const auto& path) {
                    return path.Root == nullptr || !llvm::isa<llvm::AllocaInst>(path.Root);
                })) return std::nullopt;
        std::optional<bool> result;
        for (const auto& state : nonLocalViewOwnershipStates_)
        {
            if (state.Function != function
                || !NonLocalFieldPathMatches(fieldPath, state.FieldMovePath)
                || std::none_of(fieldAddressPaths.begin(), fieldAddressPaths.end(), [&](const auto& path) {
                    return state.RootStorage == path.Root;
                }))
                continue;
            if (state.MayBeBorrowed) return true;
            result = false;
        }
        return result;
}

void LLVMBackend::CheckOwnFlagLoopBackEdge()
{
        if (ownFlagLoopReownSnapshots_.empty()
            || !IsInsertBlockLive() || IsCurrentBlockUnreachable())
            return;
        const auto& frame = ownFlagLoopReownSnapshots_.back();
        for (const auto& sink : frame.uniqueOwnerSinks)
        {
            const auto* live = FindVariableByStorage(sink.Storage);
            if (live == nullptr) continue;
            bool owningLocalCopyWasRebound = false;
            if (live->BorrowsOwningLocal && live->RarePtrs.get().OwningLocalStorage != nullptr)
            {
                auto* owner = FindVariableByStorage(live->RarePtrs.get().OwningLocalStorage);
                owningLocalCopyWasRebound = live->PointerRebound
                    || (owner != nullptr && owner->PointerRebound);
            }
            const bool localMayBeBorrowed = live->IsBorrowed || live->IsAliasBorrow
                || live->TypeAndValue.IsAlias || live->BorrowsOwnedElement
                || (live->BorrowsOwningLocal && !owningLocalCopyWasRebound)
                || LoopSinkSourceMayBorrowAddress(*live)
                || frame.mayBorrowContinueSources.contains(sink.Storage);
            if (!localMayBeBorrowed) continue;
            ReportingFileScope report(this, sink.File, sink.Line, sink.Column);
            const std::string sourceName = BorrowedSourceDiagnosticName(*live);
            if (!sink.IsUnique)
            {
                if (sourceName.empty())
                    LogError(std::format("cannot assign owning pointer '{}' from a borrowed value - "
                        "the source still owns it; use 'new', a 'move' expression, or a move-returning call",
                        sink.Destination));
                else
                    LogError(std::format("cannot assign owning pointer '{}' from borrowed value '{}' - "
                        "the source still owns it; use 'new', a 'move' expression, or a move-returning call",
                        sink.Destination, sourceName));
            }
            else
            {
                const std::string action = sink.IsReset ? "reset" : "initialize";
                if (sourceName.empty())
                    LogError(std::format("cannot {} {} '{}' from a borrowed value - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call",
                        action, sink.UniqueType, sink.Destination));
                else
                    LogError(std::format("cannot {} {} '{}' from borrowed value '{}' - the source still owns it; "
                        "use 'new', a 'move' expression, or a move-returning call",
                        action, sink.UniqueType, sink.Destination, sourceName));
            }
            return;
        }
        for (const auto& sink : frame.moveOwnerSinks)
        {
            const auto* live = FindVariableByStorage(sink.Storage);
            if (live == nullptr) continue;
            bool owningLocalCopyWasRebound = false;
            if (live->BorrowsOwningLocal && live->RarePtrs.get().OwningLocalStorage != nullptr)
            {
                auto* owner = FindVariableByStorage(live->RarePtrs.get().OwningLocalStorage);
                owningLocalCopyWasRebound = live->PointerRebound
                    || (owner != nullptr && owner->PointerRebound);
            }
            const bool localMayBeBorrowed = live->IsBorrowed || live->IsAliasBorrow
                || live->TypeAndValue.IsAlias || live->BorrowsOwnedElement
                || (live->BorrowsOwningLocal && !owningLocalCopyWasRebound)
                || LoopSinkSourceMayBorrowAddress(*live)
                || frame.mayBorrowContinueSources.contains(sink.Storage);
            if (!localMayBeBorrowed) continue;
            ReportingFileScope report(this, sink.File, sink.Line, sink.Column);
            const std::string sourceName = FindVariableNameByStorage(sink.Storage);
            const std::string borrowedSource = BorrowedSourceDiagnosticName(*live);
            LogError(std::format(
                "cannot pass borrowed pointer '{}' to move parameter '{}' of '{}' - it may "
                "refer to borrowed storage '{}', which the sink does not own",
                sourceName.empty() ? borrowedSource : sourceName, sink.Parameter,
                SpellFunctionSymbol(*this, sink.Function), borrowedSource));
            return;
        }
        for (const auto& sink : frame.moveSinkViews)
        {
            const auto* live = FindVariableByStorage(sink.Storage);
            const bool localMayBeBorrowed = live != nullptr
                && live->TypeAndValue.IsArrayView && live->OwnFlagMayBeFalse;
            const bool nonLocalMayBeBorrowed = NonLocalViewMayBeBorrowed(
                sink.Storage, sink.PathKey).value_or(false);
            if (!localMayBeBorrowed && !nonLocalMayBeBorrowed) continue;
            ReportingFileScope report(this, sink.File, sink.Line, sink.Column);
            LogError(sink.Diagnostic);
            return;
        }
}

void LLVMBackend::DiagnoseBorrowedMoveSinkArg(const DeferredText& functionName,
        const std::string& paramName, const NamedVariable& arg)
{
        // The argument NV is rebuilt by the expression walk, so the borrow bits live on the
        // binding itself - ask the live variable, not the copy. Unknown provenance ACCEPTS.
        const llvm::Value* moveSourceStorage = arg.RarePtrs.get().MoveSourceStorage != nullptr
            ? arg.RarePtrs.get().MoveSourceStorage : arg.Storage;
        const bool storageIsLocalSlot = moveSourceStorage != nullptr
            && llvm::isa<llvm::AllocaInst>(moveSourceStorage);
        const NamedVariable* live = FindVariableByStorage(moveSourceStorage);
        const bool allJoinArmsKeepOwner = live != nullptr && !live->IsOwning
            && JoinArmsStillKeepOwner(*live) && !live->RareFields.get().JoinKeepsOwnerSource.empty();

        // Non-local views have no runtime own flag; preserve the last assignment's proof instead.
        const auto nonLocalFieldMayBeBorrowed = arg.TypeAndValue.IsArrayView
            ? NonLocalViewFieldStorageMayBeBorrowed(moveSourceStorage,
                arg.RareFields.get().MoveSourceFieldPath.empty() ? FieldMoveKey(arg) : arg.RareFields.get().MoveSourceFieldPath)
            : std::optional<bool>{};
        std::string sourceRootName;
        std::string sourceFieldPath;
        const bool hasSourceFieldPath = arg.TypeAndValue.IsArrayView
            && SourceViewFieldRootAndPath(arg.SourceExpressionContext,
                sourceRootName, sourceFieldPath);
        const auto sourceRootCandidates = hasSourceFieldPath
            ? CollectSourcePointerRootCandidates(this, arg, sourceRootName)
            : std::optional<std::vector<const llvm::Value*>>{};
        const std::string candidateFieldPath = hasSourceFieldPath ? sourceFieldPath
                : (!arg.RareFields.get().MoveSourceFieldPath.empty() ? arg.RareFields.get().MoveSourceFieldPath
                : (!arg.MovePathKey.empty() ? arg.MovePathKey.get() : FieldMoveKey(arg)));
        // Undecidable provenance may reach any root: refuse when any mixed root of this function
        // has the moved path. Only a fully decided candidate set narrows the check.
        const auto sourceRootCandidatesMayBeBorrowed = sourceRootCandidates.has_value()
            ? NonLocalViewFieldCandidatesMayBeBorrowed(*sourceRootCandidates, candidateFieldPath)
            : (hasSourceFieldPath
                ? NonLocalViewFieldAnyRootMayBeBorrowed(candidateFieldPath)
                : std::optional<bool>{});
        const bool nonLocalMayBeBorrowed = !storageIsLocalSlot
            && arg.TypeAndValue.IsArrayView
            && NonLocalViewMayBeBorrowed(moveSourceStorage, arg.RareFields.get().MoveSourcePathKey.empty()
                    ? NonLocalElementPathKey(arg) : arg.RareFields.get().MoveSourcePathKey).value_or(false);
        const bool nonLocalFieldMayBeBorrowedValue = nonLocalFieldMayBeBorrowed.value_or(false);
        const bool candidateFieldMayBeBorrowedValue = sourceRootCandidatesMayBeBorrowed.value_or(false);
        const bool localMayBeBorrowed = live != nullptr
            && (live->OwnFlagMayBeFalse || allJoinArmsKeepOwner);
        bool sourceIsFrameBackedView = false;
        if (arg.IsExplicitMove && arg.TypeAndValue.IsArrayView && storageIsLocalSlot)
        {
            const auto* sourceSlot = llvm::cast<llvm::AllocaInst>(moveSourceStorage);
            auto* sourceLoad = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
            struct FrameViewProof
            {
                bool Known = false;
                bool SawFrame = false;
            };
            const bool loadReadsSourceSlot = sourceLoad != nullptr
                && sourceLoad->getPointerOperand()->stripPointerCasts() == sourceSlot;
            if (loadReadsSourceSlot)
            {
                std::unordered_map<llvm::BasicBlock*, FrameViewProof> memo;
                std::function<FrameViewProof(llvm::BasicBlock*, const llvm::Instruction*,
                    std::unordered_set<const llvm::BasicBlock*>&)> inspectReachingStore;
                inspectReachingStore = [&](llvm::BasicBlock* block,
                    const llvm::Instruction* before,
                    std::unordered_set<const llvm::BasicBlock*>& active) -> FrameViewProof
                {
                    if (block == nullptr) return {};
                    if (before == nullptr)
                        if (auto found = memo.find(block); found != memo.end()) return found->second;
                    if (!active.insert(block).second) return {};
                    const auto finishBlock = [&](FrameViewProof proof) {
                        if (before == nullptr) memo.insert_or_assign(block, proof);
                        active.erase(block);
                        return proof;
                    };
                    auto it = before != nullptr ? before->getIterator() : block->end();
                    while (it != block->begin())
                    {
                        --it;
                        const auto* instruction = &*it;
                        const auto* store = llvm::dyn_cast<llvm::StoreInst>(instruction);
                        if (store == nullptr
                            || store->getPointerOperand()->stripPointerCasts() != sourceSlot)
                            continue;
                        const llvm::Value* value = store->getValueOperand();
                        if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value);
                            constant != nullptr && constant->isNullValue())
                            return finishBlock({ true, false });
                        if (value->getType()->isPointerTy())
                        {
                            const llvm::Value* root = value->stripPointerCasts();
                            while (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(root))
                                root = gep->getPointerOperand()->stripPointerCasts();
                            if (llvm::isa<llvm::AllocaInst>(root))
                                return finishBlock({ true, true });
                        }
                        return finishBlock({});
                    }
                    FrameViewProof merged{ true, false };
                    if (llvm::pred_empty(block)) merged.Known = false;
                    for (llvm::BasicBlock* predecessor : llvm::predecessors(block))
                    {
                        const FrameViewProof path = inspectReachingStore(predecessor, nullptr, active);
                        merged.Known = merged.Known && path.Known;
                        merged.SawFrame = merged.SawFrame || path.SawFrame;
                    }
                    return finishBlock(merged);
                };
                std::unordered_set<const llvm::BasicBlock*> active;
                const FrameViewProof proof = inspectReachingStore(
                    sourceLoad->getParent(), sourceLoad, active);
                sourceIsFrameBackedView = proof.Known && proof.SawFrame;
            }
        }
        if (sourceIsFrameBackedView)
        {
            LogBorrowedMoveSlotError();
            return;
        }
        auto makeDiagnostic = [&]() {
            const std::string sourceName = !arg.FieldPathText.empty()
                    ? arg.FieldPathText.get()
                    : (arg.CallerName.empty() ? FindVariableNameByStorage(arg.Storage)
                                              : arg.CallerName.get());
            return std::format(
                "cannot move array view '{}' into move parameter '{}' of '{}' - the view may be "
                "borrowed on a runtime path, so the sink could free storage the real owner still "
                "holds. Reassign it from an owned source before passing it to a move parameter.",
                sourceName.empty() ? SpellType(*this, arg.TypeAndValue) : sourceName,
                paramName, SpellFunctionSymbol(*this, functionName.get()));
        };
        if (arg.TypeAndValue.IsArrayView
            && (localMayBeBorrowed || nonLocalMayBeBorrowed || nonLocalFieldMayBeBorrowedValue
                || candidateFieldMayBeBorrowedValue))
        {
            LogError(makeDiagnostic());
            return;
        }
        if (arg.TypeAndValue.IsArrayView && !ownFlagLoopReownSnapshots_.empty())
        {
            const std::string rootName = !arg.FieldPathRoot.empty()
                ? arg.FieldPathRoot : arg.CallerName;
            const llvm::Value* scopeStorage = moveSourceStorage;
            if (!rootName.empty())
                if (auto* resolved = FindVariableStorage(rootName).Storage) scopeStorage = resolved;

            bool hasScope = false;
            size_t scopeIndex = 0;
            for (size_t i = 0; i < stackNamedVariable.size() && !hasScope; ++i)
            {
                const auto& scope = stackNamedVariable[i];
                for (const auto& [name, variable] : scope.functionArgument)
                    if (variable.Storage == scopeStorage) { scopeIndex = i; hasScope = true; break; }
                if (hasScope) break;
                for (const auto& [name, variable] : scope.namedVariable)
                    if (variable.Storage == scopeStorage) { scopeIndex = i; hasScope = true; break; }
            }
            const bool isGlobal = llvm::isa_and_nonnull<llvm::GlobalVariable>(scopeStorage);
            if (hasScope || isGlobal)
            {
                const std::string pathKey = arg.RareFields.get().MoveSourcePathKey.empty()
                ? NonLocalElementPathKey(arg) : arg.RareFields.get().MoveSourcePathKey;
                const std::string diagnostic = makeDiagnostic();
                for (auto& frame : ownFlagLoopReownSnapshots_)
                    if (isGlobal || scopeIndex < frame.scopeDepth)
                        frame.moveSinkViews.push_back({ moveSourceStorage, pathKey, diagnostic,
                            sourceFileName, currentLine, currentColumn });
            }
        }
        // A lambda capture lives in the closure env, not a local alloca: it is still checked below.
        const bool envCapture = arg.IsClosureBorrowCapture
            || (live != nullptr && live->IsClosureBorrowCapture);
        // BORSINK: asked last, and on the paths that accept below, so the older diagnostics keep their text.
        auto checkProvenLocal = [&] {
            if (arg.FieldName.empty())
                if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
                    load != nullptr && !load->hasMetadata("cflat.join-temp")
                    && llvm::isa<llvm::AllocaInst>(load->getPointerOperand()))
                    RecordBorrowSink(SpellFunctionSymbol(*this, functionName.get()), paramName, load);
        };
        if ((!storageIsLocalSlot && !envCapture) || !arg.FieldName.empty())
        {
            // `new T(b)` hands the value over with no storage.
            if (moveSourceStorage == nullptr) checkProvenLocal();
            return;
        }
        const bool argOwns = arg.IsOwning || arg.IsOwningStruct || arg.IsOwningString
            || arg.OwnsInterfaceBox
            || (live != nullptr && (live->IsOwning || live->IsOwningStruct
                                    || live->IsOwningString || live->IsNewAllocated))
            || (!arg.CallerName.empty() && IsVariableOwning(arg.CallerName));
        if (argOwns || BorrowProofRetiredByRebind(arg)
            || (live != nullptr && BorrowProofRetiredByRebind(*live)))
        {
            checkProvenLocal();
            return;
        }
        // The capture copied a value the outer binding had rebound to an owner: the direct sink is accepted.
        if (arg.IsClosureRetiredCapture || (live != nullptr && live->IsClosureRetiredCapture))
        {
            checkProvenLocal();
            return;
        }
        const bool directBorrowParam = !arg.CallerName.empty()
            && IsFunctionParameter(arg.CallerName);
        // A local read out of a FIELD of the borrowed parameter copies an OWNING SLOT, not the
        // parameter - that is exactly the legal idiom, so it is not reached by this rule.
        const bool throughField = arg.BorrowedThroughField
            || (live != nullptr && live->BorrowedThroughField);
        const std::string borrowOrigin = throughField ? std::string()
            : (!arg.BorrowedOrigin.empty()
               ? arg.BorrowedOrigin.get()
                    : (live != nullptr && live->IsBorrowed ? live->BorrowedOrigin.get() : std::string()));
        const bool copiedFromBorrowParam = !directBorrowParam
            && !borrowOrigin.empty() && IsFunctionParameter(borrowOrigin);
        // A by-value lambda capture of a borrowed pointer (foreach element, borrowed parameter) is a
        // borrow inside the body: the closure env does not own the pointee.
        const bool capturedBorrow = !throughField
            && (arg.IsClosureBorrowCapture || (live != nullptr && live->IsClosureBorrowCapture));
        if (directBorrowParam || copiedFromBorrowParam || capturedBorrow)
        {
                const std::string capturedName = arg.CallerName.empty() ? borrowOrigin : arg.CallerName.get();
            const std::string sourceName = directBorrowParam
                ? std::format("borrowed parameter '{}'", arg.CallerName)
                : capturedBorrow
                    ? std::format("borrowed pointer '{}' captured by a lambda", capturedName)
                : std::format("borrowed pointer '{}' (copied from parameter '{}')",
                              capturedName, borrowOrigin);
                const std::string declName = directBorrowParam ? arg.CallerName.get()
                : (capturedBorrow ? capturedName : borrowOrigin);
            LogBorrowedPointerMoveSinkError(sourceName, paramName,
                SpellFunctionSymbol(*this, functionName.get()), declName);
            return;
        }
        // A plain copy of a live OWNING local (`P* view = n;`) is the same double free.
        const NamedVariable& copy = live != nullptr ? *live : arg;
        if (!directBorrowParam && !throughField && copy.BorrowsOwningLocal
            && OwningLocalCopyStillAliases(copy))
        {
            LogOwningLocalCopyMoveSinkError(
                    arg.CallerName.empty() ? FindVariableNameByStorage(arg.Storage) : arg.CallerName.get(),
                copy.RareFields.get().OwningLocalOrigin, paramName, SpellFunctionSymbol(*this, functionName.get()),
                copy.RarePtrs.get().OwningLocalStorage);
            return;
        }
        checkProvenLocal();
}

void LLVMBackend::DiagnoseBorrowedViewFieldMoveArg(const DeferredText& functionName,
        const std::string& paramName, const NamedVariable& arg,
        const std::vector<std::string>& fieldPaths, bool isMethodReceiver)
{
        if ((!arg.TypeAndValue.Pointer && !arg.TypeAndValue.ElemPointer)
            && !isMethodReceiver) return;
        if (fieldPaths.empty()) return;
        const llvm::Value* rootStorage = arg.Primary != nullptr
            && arg.Primary->getType()->isPointerTy() ? arg.Primary : arg.Storage;
        if (rootStorage == nullptr || !rootStorage->getType()->isPointerTy()) return;
        // A summarized helper may move through any root the pointer argument can hold, so the
        // candidate roots of a plain pointer identifier are checked as well.
        const std::string argName = arg.SourceExpressionContext != nullptr
            ? std::string(SimpleIdentifierExpressionName(arg.SourceExpressionContext)) : std::string{};
        const auto argRoots = !argName.empty()
            ? CollectSourcePointerRootCandidates(this, arg, argName)
            : std::optional<std::vector<const llvm::Value*>>{};
        for (const auto& fieldPath : fieldPaths)
        {
            const bool candidateBorrowed = !argName.empty() && (argRoots.has_value()
                ? NonLocalViewFieldCandidatesMayBeBorrowed(*argRoots, fieldPath)
                : NonLocalViewFieldAnyRootMayBeBorrowed(fieldPath)).value_or(false);
            // Decided candidates are exact; the every-stored-value fallback is for undecided ones.
            const bool storageBorrowed = !argRoots.has_value()
                && NonLocalViewFieldMayBeBorrowed(rootStorage, fieldPath).value_or(false);
            if (!candidateBorrowed && !storageBorrowed) continue;
            const std::string sourceName = !arg.CallerName.empty()
                ? arg.CallerName.get()
                    : (!arg.FieldPathText.empty() ? arg.FieldPathText.get()
                    : FindVariableNameByStorage(arg.Storage));
            LogError(std::format(
                "cannot call '{}' through '{}' for parameter '{}' - array view field '{}': the view "
                "may be borrowed on a runtime path, so the callee's move sink could free storage the "
                "real owner still holds. Reassign the field from an owned source before calling.",
                SpellFunctionSymbol(*this, functionName.get()), sourceName.empty() ? "<pointer>" : sourceName,
                paramName, fieldPath));
            return;
        }
}

std::string LLVMBackend::ImplicitOutlivingOwnerConsumeError(const NamedVariable& srcNV,
        bool srcIsMove, bool throughPointer, bool renamedGlobals) const
{
        throughPointer = throughPointer || srcNV.FieldPathHasPointerDereference;
        if (srcIsMove || srcNV.IsExplicitMove
            || (srcNV.Storage == nullptr && !srcNV.IsStaticLocal
                && !srcNV.FieldPathHasPointerDereference))
            return {};
        // Field and element Storage is a GEP; ask about its root allocation.
        const llvm::Value* obj = srcNV.Storage;
        for (int hop = 0; obj != nullptr && hop < 8; hop++)
        {
            if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(obj))
            { obj = gep->getPointerOperand(); continue; }
            if (auto* bc = llvm::dyn_cast<llvm::BitCastOperator>(obj))
            { obj = bc->getOperand(0); continue; }
            break;
        }
        std::string globalName;
        if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(obj))
        {
            globalName = global->getName().str();
            // User globals are recorded here; compiler globals (literal pools, vtables) are not.
            if (globalVariableTypes.find(globalName) == globalVariableTypes.end())
            {
                globalName.clear();
                // A namespace member's LLVM symbol can be renamed; find it by storage when asked.
                if (renamedGlobals)
                    for (const auto& [userName, slot] : globalNamedVariable)
                        if (slot == global) { globalName = userName; break; }
            }
        }
        const bool outlivingGlobal = !globalName.empty();
        // A declared `move` value is consumable out of frame storage; out of global or static storage it is not.
        if (srcNV.TypeAndValue.IsMove && !srcNV.IsStaticLocal && !outlivingGlobal) return {};
        const bool alreadyCheckedBorrow = srcNV.RootIsBorrowedByValueParam
            || srcNV.RootIsAliasBorrowLocal || srcNV.PointsToBorrowedByValueParam
            || (srcNV.IsBorrowed && !srcNV.BorrowedOrigin.empty()
                && IsFunctionParameter(srcNV.BorrowedOrigin));
        const bool outlivingPointer = srcNV.FieldPathHasPointerDereference
            && (srcNV.TypeAndValue.IsUnique || srcNV.IsUniqueFieldAlias)
            && !srcNV.FieldPathPointerFrameLocal && !alreadyCheckedBorrow;
        if (!srcNV.IsStaticLocal && !outlivingGlobal && !outlivingPointer) return {};

        std::string spelling = outlivingPointer && !srcNV.FieldPathRoot.empty()
            ? srcNV.FieldPathRoot : srcNV.CallerName;
        if (spelling.empty())
            spelling = !globalName.empty() ? globalName
                    : !srcNV.FieldPathRoot.empty() ? srcNV.FieldPathRoot.get() : srcNV.FieldName.get();
        std::string movePath = FieldMoveKey(srcNV);
        // A path that is the field alone (`sp->p`): the root itself is the pointer dereferenced.
        const bool rootIsDereferenced = !movePath.empty() && movePath == srcNV.FieldName;
        if (movePath.empty() && !srcNV.FieldName.empty()) movePath = srcNV.FieldName;
        if (!movePath.empty())
            spelling += movePath.front() == '[' ? movePath : "." + movePath;
        if (outlivingPointer && !srcNV.IsStaticLocal && !outlivingGlobal)
            return std::format(
                "cannot consume owning value '{}' out of storage that outlives this function - "
                "the pointer target is not proven local to this frame, so the owning field may "
                "still be responsible for cleanup when this function returns. Write 'move {}' to "
                "take the value and re-initialize the storage, or give '{}' a 'copy()' method "
                "and copy it.",
                spelling, spelling, SpellType(*this, srcNV.TypeAndValue));
        // Read through a pointer from static storage: the target is unknown, so no storage is named.
        // Only a directly dereferenced static pointer (`sp->p`) is named; deeper paths stay pointer-agnostic.
        const std::string& pointerRoot = srcNV.FieldPathRoot.empty() ? srcNV.CallerName : srcNV.FieldPathRoot;
        if (throughPointer && srcNV.IsStaticLocal && !outlivingGlobal && rootIsDereferenced
            && !pointerRoot.empty())
            return std::format(
                "cannot consume owning value '{}' through static pointer '{}' - the pointer may target a "
                "global or 'static' local, which is never re-initialized between entries, so this store "
                "empties it and the next execution reads an empty value. Write 'move {}' to take the value "
                "and re-initialize the storage, or give '{}' a 'copy()' method and copy it.",
                spelling, pointerRoot, spelling, SpellType(*this, srcNV.TypeAndValue));
        if (throughPointer && srcNV.IsStaticLocal && !outlivingGlobal)
            return std::format(
                "cannot consume owning value '{}' reached through a pointer out of static storage - the "
                "pointer may target a global or 'static' local, which is never re-initialized between "
                "entries, so this store empties it and the next execution reads an empty value. Write "
                "'move {}' to take the value and re-initialize the storage, or give '{}' a 'copy()' method "
                "and copy it.",
                spelling, spelling, SpellType(*this, srcNV.TypeAndValue));
        return std::format(
            "cannot consume owning value '{}' out of storage that outlives this function - a global "
            "or 'static' local is never re-initialized between entries, so this store empties it and "
            "the next execution reads an empty value. Write 'move {}' to take the value and "
            "re-initialize the storage, or give '{}' a 'copy()' method and copy it.",
            spelling, spelling, SpellType(*this, srcNV.TypeAndValue));
}

std::string LLVMBackend::ImplicitThisFieldConsumeError(const NamedVariable& srcNV,
        bool srcIsMove) const
{
        if (srcIsMove || srcNV.IsExplicitMove) return {};
        std::string fieldPath;
        if (srcNV.RootIsBorrowedThisField)
            fieldPath = srcNV.ThisFieldPath;
        if (fieldPath.empty())
            for (const auto& source : srcNV.ConditionalMoveSources)
                if (source.RootIsBorrowedThisField && !source.ThisFieldPath.empty())
                {
                    fieldPath = source.ThisFieldPath;
                    break;
                }
        if (fieldPath.empty()) return {};
        return std::format(
            "cannot consume owning field '{}' out of the borrowed receiver 'this' - write "
            "'move {}' to take the value and leave the field empty",
            fieldPath, fieldPath);
}

bool LLVMBackend::IsFunctionValueType(const TypeAndValue& type) const
{
        return type.IsFunctionPointer || type.TypeName == "__c_fn_ptr"
            || type.TypeName == "__closure_fat_ptr" || IsEncodedClosureType(type.TypeName);
}

/*
 * Explicit `move f` of a function value (thin or fat) into a BY-VALUE parameter: store null into
 * the source and mark it readable-as-null. A reference sink (C++ T&& / T&, or a slot the callee
 * binds, IsCxxReferenceSink) keeps the source. Returns true when the source was nulled.
 */
bool LLVMBackend::NullExplicitFunctionMoveToValue(const TypeAndValue& param, const NamedVariable& arg)
{
        const TypeAndValue& movedType = arg.HasOriginalArgumentType
                    ? arg.OriginalArgumentType.get() : arg.TypeAndValue;
        if (!arg.IsExplicitMove || !IsFunctionValueType(movedType)) return false;
        if (param.Pointer || param.IsAlias || param.IsRvalueRef || param.CxxRefLevel >= 0
            || arg.IsCxxReferenceSink)
            return false;
                    const std::string name = arg.CallerName.empty() ? arg.TypeAndValue.VariableName : arg.CallerName.get();
        const std::string path = FieldMoveKey(arg);
        llvm::Value* storage = arg.Storage;
        if (storage == nullptr && path.empty() && !arg.IsElementAccess && !name.empty())
            storage = FindVariableStorage(name).Storage;
        llvm::Type* valueType = arg.Primary != nullptr ? arg.Primary->getType() : GetType(movedType);
        if (storage != nullptr && valueType != nullptr)
            builder->CreateStore(llvm::Constant::getNullValue(valueType), storage);
        if (path.empty() && !arg.IsElementAccess && arg.FieldName.empty()
            && arg.OwningStructName.empty() && !name.empty())
            MarkVariableExplicitlyMovedNull(name);
        return true;
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::CheckDuplicateMoveParamSources(
        const std::vector<TypeAndValue>& params, const std::vector<NamedVariable>& args)
{
        struct SourceIdentity
        {
            const llvm::Value* Storage = nullptr;
            std::string Path;
            std::string Subject;
        };
        std::vector<SourceIdentity> consumed;
        auto isPathPrefix = [](const std::string& prefix, const std::string& path) {
            return path.size() > prefix.size()
                && path.compare(0, prefix.size(), prefix) == 0
                && (path[prefix.size()] == '.' || path[prefix.size()] == '[');
        };
        auto pathsOverlap = [&](const std::string& left, const std::string& right) {
            return left == right || left.empty() || right.empty()
                || isPathPrefix(left, right) || isPathPrefix(right, left);
        };
        auto addSource = [&](std::vector<SourceIdentity>& target, const llvm::Value* storage,
                const std::string& path, const std::string& subject, bool conditionalArm) {
            if (storage == nullptr) return;
            for (const auto& prior : target)
                if (prior.Storage == storage && pathsOverlap(prior.Path, path))
                {
                    if (conditionalArm) return;
                    const std::string& outerSubject = path.size() < prior.Path.size()
                        ? subject : prior.Subject;
                    LogError(std::format("use of moved variable '{}'", outerSubject));
                }
            target.push_back({ storage, path, subject });
        };
        auto isTrackedSource = [&](const NamedVariable& value) {
            if (value.IsBorrowed || value.IsBorrowedOwningValue || value.IsAliasBorrow
                || value.BorrowsOwnedString || value.BorrowsOwnedElement
                || value.TypeAndValue.IsAlias)
                return false;
            const auto& type = value.HasOriginalArgumentType
                    ? value.OriginalArgumentType.get() : value.TypeAndValue;
            if (type.Pointer)
                return value.IsOwning || value.IsOwningString || value.IsOwningStruct
                    || IsVariableOwning(value.CallerName)
                    || IsVariableOwningString(value.CallerName)
                    || IsCoreUniqueType(type.TypeName);
            if (type.TypeName.empty()) return false;
            llvm::Type* valueType = GetType(type);
            return IsOwningValueType(type.TypeName) || IsCoreUniqueType(type.TypeName)
                || (valueType != nullptr && valueType->isStructTy());
        };
        auto resolvedStorage = [&](const std::string& root, const llvm::Value* fallback) {
            if (!root.empty())
                if (llvm::Value* storage = FindVariableStorage(root).Storage)
                    return static_cast<const llvm::Value*>(storage);
            return fallback;
        };
        auto subjectFor = [&](const NamedVariable& value, const std::string& path) {
            if (!value.FieldPathText.empty()) return value.FieldPathText.get();
            std::string subject = !value.CallerName.empty()
                ? value.CallerName.get() : value.TypeAndValue.VariableName;
            if (!path.empty() && subject.find('.') == std::string::npos)
                subject += (path.front() == '[' ? "" : ".") + path;
            return subject.empty() ? SpellType(*this, value.TypeAndValue) : subject;
        };
        for (size_t i = 0; i < params.size() && i < args.size(); ++i)
        {
            if (!params[i].IsMove && (params[i].Pointer || params[i].IsAlias
                || !IsCoreUniqueType(params[i].TypeName)))
                continue;
            auto collect = [&](auto&& self, const NamedVariable& value) -> void {
                if (value.IsTupleLiteral)
                {
                    for (const auto& element : value.RareFields.get().TupleLiteralElements)
                        self(self, element);
                    return;
                }
                if (!isTrackedSource(value)) return;
                if (!value.ConditionalMoveSources.empty())
                {
                    std::vector<SourceIdentity> alternatives;
                    for (const auto& source : value.ConditionalMoveSources)
                    {
                        if (!source.MoveParamSinkArgument || source.BorrowedPointer
                            || source.MovePathHasDynamicIndex)
                            continue;
                        const std::string path = !source.MovePathKey.empty()
                            ? source.MovePathKey : source.FieldName;
                        std::string subject = source.CallerName;
                        if (!path.empty()) subject += (path.front() == '[' ? "" : ".") + path;
                        const llvm::Value* storage = resolvedStorage(source.CallerName,
                            source.Storage);
                        addSource(alternatives, storage, path, subject, true);
                    }
                    for (const auto& source : alternatives)
                        addSource(consumed, source.Storage, source.Path, source.Subject, false);
                    return;
                }
                if (value.MovePathHasDynamicIndex) return;
                const std::string path = FieldMoveKey(value);
                const std::string root = !value.FieldPathRoot.empty()
                    ? value.FieldPathRoot : value.CallerName;
                const llvm::Value* storage = resolvedStorage(root, value.Storage);
                addSource(consumed, storage, path, subjectFor(value, path), false);
            };
            collect(collect, args[i]);
        }
}

namespace
{
    // `prefix` names `path` itself or a part containing it. An unknown index matches nothing.
    bool PlacePathContains(const std::string& prefix, const std::string& path)
    {
        if (prefix.find("[?]") != std::string::npos || path.find("[?]") != std::string::npos) return false;
        if (prefix.empty() || prefix == path) return true;
        return path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0
            && (path[prefix.size()] == '.' || path[prefix.size()] == '[');
    }

    std::string PlaceIndexComponent(antlr4::tree::ParseTree* index)
    {
        if (auto* identifier = BareIdentifierInExpression(index)) return "[$" + identifier->getText() + "]";
        while (auto* rule = TreeAs<antlr4::ParserRuleContext>(index))
        {
            if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(rule);
                primary != nullptr && primary->Constant() != nullptr)
                return "[" + primary->Constant()->getText() + "]";
            if (rule->children.size() != 1) break;
            index = rule->children.front();
        }
        return "[?]";
    }
}

/*
 * The variables (and field / element paths) an argument expression hands on: through parentheses,
 * casts, unary `&` / `*`, member and element access, `?:` / `??` arms and pointer arithmetic.
 * `consuming` also looks through `move`. A call result is unknown and yields nothing.
 */
void LLVMBackend::CollectArgumentPlaces(antlr4::tree::ParseTree* node, bool consuming,
        bool pointerArithmetic, bool address, std::vector<ArgumentPlace>& places)
{
        if (node == nullptr) return;
        auto recurse = [&](antlr4::tree::ParseTree* child, bool childAddress) {
            CollectArgumentPlaces(child, consuming, pointerArithmetic, childAddress, places);
        };
        const size_t first = places.size();
        if (auto* conditional = RuleAs<CFlatParser::ConditionalExpressionContext>(node);
            conditional != nullptr && conditional->children.size() > 1)
        {
            if (conditional->QuestionQuestion() == nullptr) recurse(conditional->expression(), address);
            else recurse(conditional->logicalOrExpression(), address);
            recurse(conditional->conditionalExpression(), address);
            for (size_t p = first; p < places.size(); ++p) places[p].arm = true;
            return;
        }
        if (auto* additive = RuleAs<CFlatParser::AdditiveExpressionContext>(node);
            additive != nullptr && additive->children.size() > 1)
        {
            if (pointerArithmetic)
                for (auto* child : additive->multiplicativeExpression()) recurse(child, address);
            for (size_t p = first; p < places.size(); ++p) places[p].offset = true;
            return;
        }
        if (auto* cast = RuleAs<CFlatParser::CastExpressionContext>(node);
            cast != nullptr && cast->castExpression() != nullptr)
            return recurse(cast->castExpression(), address);
        if (auto* move = RuleAs<CFlatParser::MoveExpressionContext>(node))
        {
            if (consuming) recurse(move->unaryExpression(), address);
            return;
        }
        if (auto* unary = RuleAs<CFlatParser::UnaryExpressionContext>(node);
            unary != nullptr && unary->unaryOperator() != nullptr && unary->castExpression() != nullptr
            && unary->children.front() == unary->unaryOperator())
        {
            const auto kind = unary->unaryOperator()->getStart()->getType();
            if (kind == CFlatParser::And) recurse(unary->castExpression(), true);
            else if (kind == CFlatParser::Star)
            {
                recurse(unary->castExpression(), address);
                for (size_t p = first; p < places.size(); ++p) places[p].deref = true;
            }
            return;
        }
        if (auto* primary = RuleAs<CFlatParser::PrimaryExpressionContext>(node))
        {
            if (primary->expression() != nullptr && primary->NameOf() == nullptr && primary->TypeOf() == nullptr)
                return recurse(primary->expression(), address);
            auto* identifier = primary->genericIdentifier();
            if (identifier == nullptr || identifier->Identifier() == nullptr
                || identifier->genericTypeParameters() != nullptr || primary->children.size() != 1)
                return;
            const std::string name = identifier->Identifier()->getText();
            // A field named bare inside a method is `this.name`.
            if (FindLiveNamedVariable(name) == nullptr)
                if (const NamedVariable* self = FindLiveNamedVariable("this"))
                {
                    const StructData record = GetDataStructure(self->TypeAndValue.TypeName);
                    for (const auto& field : record.StructFields)
                        if (field.VariableName == name)
                        {
                            places.push_back({ "this", name, address });
                            return;
                        }
                }
            places.push_back({ name, {}, address });
            return;
        }
        if (auto* postfix = RuleAs<CFlatParser::PostfixExpressionContext>(node);
            postfix != nullptr && postfix->children.size() > 1)
        {
            CollectPostfixPlaces(postfix, postfix->children.size(), consuming, pointerArithmetic, address, places);
            return;
        }
        if (auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
            rule != nullptr && rule->children.size() == 1)
            recurse(rule->children.front(), address);
}

// `a.b.m(x)`: the places of `a.b`, found through an explicit argument's tree. `m(x)` names `this`.
void LLVMBackend::CollectReceiverPlaces(const std::vector<NamedVariable>& args,
        std::vector<ArgumentPlace>& places)
{
        antlr4::tree::ParseTree* list = nullptr;
        for (size_t i = 1; i < args.size() && list == nullptr; ++i)
            for (antlr4::tree::ParseTree* node = args[i].ConsumeContext; node != nullptr; node = node->parent)
                if (RuleAs<CFlatParser::ArgumentExpressionListContext>(node) != nullptr)
                {
                    list = node;
                    break;
                }
        auto* postfix = list == nullptr ? nullptr
            : RuleAs<CFlatParser::PostfixExpressionContext>(list->parent);
        if (postfix == nullptr) return;
        size_t end = 0;
        while (end < postfix->children.size() && postfix->children[end] != list) ++end;
        // Back over `(`, the generic arguments and the member name to the `.` / `->`.
        while (end > 1)
        {
            auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(postfix->children[--end]);
            const size_t kind = terminal != nullptr ? terminal->getSymbol()->getType() : 0;
            if (kind == CFlatParser::Dot || kind == CFlatParser::Arrow || kind == CFlatParser::QuestionDot)
            {
                CollectPostfixPlaces(postfix, end, false, false, false, places);
                return;
            }
        }
        places.push_back({ "this", {}, false });
}

// The places of the first `end` children of a postfix chain.
void LLVMBackend::CollectPostfixPlaces(antlr4::ParserRuleContext* postfix, size_t end, bool consuming,
        bool pointerArithmetic, bool address, std::vector<ArgumentPlace>& places)
{
        const size_t first = places.size();
        CollectArgumentPlaces(postfix->children.front(), consuming, pointerArithmetic, address, places);
        for (size_t i = 1; i < end; ++i)
        {
            auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(postfix->children[i]);
            const size_t kind = terminal != nullptr ? terminal->getSymbol()->getType() : 0;
            std::string step;
            if (kind == CFlatParser::LeftBracket && i + 2 < end)
            {
                step = PlaceIndexComponent(postfix->children[i + 1]);
                auto* index = TreeAs<antlr4::ParserRuleContext>(postfix->children[i + 1]);
                for (size_t p = first; p < places.size(); ++p) places[p].subscripts.push_back(index);
                i += 2;
            }
            else if ((kind == CFlatParser::Dot || kind == CFlatParser::Arrow
                      || kind == CFlatParser::QuestionDot) && i + 1 < end
                     && RuleAs<CFlatParser::MemberNameTokenContext>(postfix->children[i + 1]) != nullptr)
                step = "." + postfix->children[++i]->getText();
            else
            {
                places.resize(first);   // a call, `++`, ...: the result is not this place
                return;
            }
            for (size_t p = first; p < places.size(); ++p)
                places[p].path += places[p].path.empty() && step.front() == '.' ? step.substr(1) : step;
        }
}

// A non-owning raw pointer or array view: moving its holder leaves what it leads to alone.
bool LLVMBackend::LeadsToOtherObject(const TypeAndValue& type) const
{
        return (type.Pointer || type.IsArrayView) && type.ConstArraySize == 0 && !type.IsUnique
            && !IsCoreUniqueType(type.TypeName);
}

std::optional<LLVMBackend::TypeAndValue> LLVMBackend::PlaceType(const ArgumentPlace& place, bool& isCall,
        size_t& through) const
{
        isCall = false;
        through = 0;
        size_t subscript = 0;
        TypeAndValue type;
        auto* self = const_cast<LLVMBackend*>(this);
        if (const NamedVariable* local = self->FindLiveNamedVariable(place.name)) type = local->TypeAndValue;
        else if (auto global = globalVariableTypes.find(place.name); global != globalVariableTypes.end())
            type = global->second;
        else return std::nullopt;
        auto record = [&](const std::string& name) {
            return dataStructures.find(ResolveTypeAlias(name));
        };
        // `unique<T>` holds its target in its only field.
        auto unwrap = [&]() {
            if (!IsCoreUniqueType(type.TypeName)) return true;
            auto found = record(type.TypeName);
            if (found == dataStructures.end() || found->second.StructFields.empty()) return false;
            type = found->second.StructFields.front();
            return true;
        };
        const std::string& path = place.path;
        for (size_t at = 0; at < path.size();)
        {
            // What a raw pointer or a view leads to belongs to another object.
            if (LeadsToOtherObject(type)) through = at;
            if (path[at] == '.') ++at;
            if (path[at] != '[')
            {
                const size_t end = std::min(path.find_first_of(".[", at), path.size());
                const std::string field = path.substr(at, end - at);
                at = end;
                if (!unwrap()) return std::nullopt;
                auto found = record(type.TypeName);
                if (found == dataStructures.end()) return std::nullopt;
                const auto& fields = found->second.StructFields;
                auto match = std::find_if(fields.begin(), fields.end(),
                    [&](const auto& candidate) { return candidate.VariableName == field; });
                if (match == fields.end()) return std::nullopt;
                type = *match;
                continue;
            }
            const bool throughDeref = place.deref && at == 0;
            at = path.find(']', at);
            if (at == std::string::npos) return std::nullopt;
            ++at;
            const size_t index = subscript++;
            if (type.ConstArraySize > 0)
            {
                if (!type.Rare.get().ConstInnerDimensions.empty()) return std::nullopt;
                type.ConstArraySize = 0;
                continue;
            }
            if (type.IsArrayView) return std::nullopt;
            if (throughDeref && !unwrap()) return std::nullopt;
            if (type.Pointer && !throughDeref)
            {
                if (type.ValuePointerDepth() > 1) return std::nullopt;
                type.Pointer = false;
                continue;
            }
            // The overload the call resolved decides; a subscript that calls none falls back.
            if (index < place.subscripts.size())
                if (auto resolved = subscriptResults_.find(place.subscripts[index]); resolved != subscriptResults_.end())
                {
                    if (!resolved->second.IsAlias)
                    {
                        isCall = true;
                        return std::nullopt;
                    }
                    type = resolved->second;
                    continue;
                }
            auto operators = functionTable.find("operator[]");
            if (operators == functionTable.end() || IsCoreUniqueType(type.TypeName)) return std::nullopt;
            const std::string owner = ResolveTypeAlias(type.TypeName);
            auto match = std::find_if(operators->second.begin(), operators->second.end(), [&](const auto& symbol) {
                return !symbol.Parameters.empty() && ResolveTypeAlias(symbol.Parameters.front().TypeName) == owner;
            });
            if (match == operators->second.end()) return std::nullopt;
            if (!match->ReturnsAlias && !match->ReturnType.IsAlias)
            {
                isCall = true;
                return std::nullopt;
            }
            type = match->ReturnType;
        }
        // `*p` reads what the final pointer leads to.
        if (place.deref && LeadsToOtherObject(type)) through = path.size();
        return type;
}

// After a call: every place it took ownership of, for the enclosing call's argument checks.
LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::NoteCallArgumentConsumes(
        const std::vector<TypeAndValue>& params, const std::vector<NamedVariable>& args)
{
        if (!builder || !builder->GetInsertBlock()) return;
        std::vector<ArgumentPlace> places;
        for (size_t i = 0; i < params.size() && i < args.size(); ++i)
        {
            const TypeAndValue& param = params[i];
            if (args[i].ConsumeContext == nullptr || (!param.IsMove && !args[i].IsExplicitMove))
                continue;
            const bool cxxValue = !param.Pointer && IsCxxRecord(param.TypeName) && !IsCppStructName(param.TypeName);
            if (cxxValue || (!param.Pointer && !param.IsFatInterfaceValue() && !param.IsFunctionPointer
                             && !IsCoreUniqueType(param.TypeName) && !IsOwningValueType(param.TypeName)))
                continue;
            places.clear();
            CollectArgumentPlaces(args[i].ConsumeContext, true, false, false, places);
            for (const auto& place : places)
            {
                consumeLog_.push_back({ builder->GetInsertBlock()->getParent(), place.name, place.path,
                                        consumeArgTag_ });
                if (!place.path.empty()) consumedFieldRoots_.push_back(place.name);
            }
        }
}

/*
 * Arguments evaluate left to right and this runs before the call: refuse an argument that borrows a
 * place a later argument's nested call consumed, and one that reads a unique<T> an earlier argument
 * of this call moves. The same steps written as separate statements are refused.
 */
LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::CheckConsumedCallArguments(
        const std::vector<TypeAndValue>& params, const std::vector<NamedVariable>& args,
        bool calleeIsMethod, const std::vector<std::vector<ArgumentPlace>>* collected)
{
        if (!builder || !builder->GetInsertBlock()) return;
        llvm::Function* function = builder->GetInsertBlock()->getParent();
        const size_t count = std::min(params.size(), args.size());
        std::vector<ArgumentPlace> places;
        auto refuseAt = [&](antlr4::ParserRuleContext* at, const std::string& message) {
            if (at != nullptr && at->getStart() != nullptr)
            {
                currentLine = static_cast<int>(at->getStart()->getLine());
                currentColumn = static_cast<int>(at->getStart()->getCharPositionInLine());
            }
            LogError(message);
        };
        // Entries past the last argument are this call's own lowering.
        size_t evaluated = 0;
        for (size_t i = 0; i < count; ++i)
            evaluated = std::max<size_t>(evaluated, args[i].ConsumeMark);
        evaluated = std::min(evaluated == 0 ? 0 : evaluated - 1, consumeLog_.size());
        for (size_t i = 0; i < count && evaluated != 0; ++i)
        {
            const NamedVariable& arg = args[i];
            const TypeAndValue& param = params[i];
            if (arg.ConsumeMark == 0 || arg.ConsumeMark - 1 >= evaluated || param.IsMove)
                continue;
            const bool receiver = calleeIsMethod && i == 0;
            const bool byRef = param.IsAlias || param.CxxConstRef();
            const bool cxxClass = IsCxxRecord(param.TypeName) && !IsCppStructName(param.TypeName);
            // A by-value native argument owning heap shares it with the source: a borrow too.
            const bool ownerCopy = arg.ConsumeBorrowed || (!param.Pointer && !byRef && !cxxClass
                && (param.IsFatInterfaceValue() || param.IsArrayView || param.IsFunctionPointer
                    || IsOwningValueType(param.TypeName) || GetEncodedClosureType(param.TypeName) != nullptr));
            if (!param.Pointer && !byRef && !ownerCopy && !receiver && !param.IsArrayView) continue;
            places.clear();
            if (receiver)
                CollectReceiverPlaces(args, places);
            if (collected != nullptr)
                places = (*collected)[i];
            else if (arg.ConsumeContext != nullptr)
                CollectArgumentPlaces(arg.ConsumeContext, false, param.Pointer, false, places);
            else if (places.empty() && !arg.ConsumeName.empty())
                places.push_back({ arg.ConsumeName, arg.ConsumePath, false });
            for (const auto& place : places)
            {
                bool isCall = false;
                size_t through = 0;
                const std::optional<TypeAndValue> type = PlaceType(place, isCall, through);
                if (isCall) continue;
                const bool rawPlace = type && LeadsToOtherObject(*type);
                // A method on a raw pointer takes the pointer's value, not the place.
                const bool storage = place.address || byRef
                    || (receiver && !arg.TypeAndValue.Pointer && !rawPlace);
                // A moved-from C++ object stays readable.
                if (storage && cxxClass && param.PointerDepth <= 1) continue;
                // A moved global or `this` field stays usable: only a moved local may not be re-read.
                if (storage && (place.name == "this"
                        ? !place.path.empty() && place.path.find_first_of(".[") == std::string::npos
                        : place.path.empty() && globalNamedVariable.count(place.name) != 0
                            && FindLiveNamedVariable(place.name) == nullptr))
                    continue;
                // An integer offset lends nothing; a `?:` join copies a `string` or closure arm.
                if (type && place.offset && !place.address && !type->Pointer && type->ConstArraySize == 0 && !type->IsArrayView
                    && !IsCoreUniqueType(type->TypeName))
                    continue;
                if (type && place.arm && !place.address && !type->Pointer && type->ConstArraySize == 0
                    && (ResolveTypeAlias(type->TypeName) == "string" || type->IsFunctionPointer
                        || GetEncodedClosureType(type->TypeName) != nullptr))
                    continue;
                // The value of a raw pointer or a view does not live in the object its holder is moved out of, and
                // nothing reached through one does.
                if (!storage && rawPlace) through = place.path.size();
                const std::string stepped = place.path.substr(0, through);
                for (size_t e = arg.ConsumeMark - 1; e < evaluated; ++e)
                {
                    const ConsumeRecord& consume = consumeLog_[e];
                    if (consume.function != function || consume.name != place.name) continue;
                    if (!PlacePathContains(consume.path, place.path)
                        && !(ownerCopy && PlacePathContains(place.path, consume.path)))
                        continue;
                    if (through != 0 && consume.path != stepped && PlacePathContains(consume.path, stepped))
                        continue;
                    bool ownMove = false;
                    antlr4::ParserRuleContext* consumer = nullptr;
                    uint32_t consumerMark = 0;
                    for (size_t k = 0; k < count; ++k)
                    {
                        if (consume.directArg != nullptr && args[k].ConsumeContext == consume.directArg)
                            ownMove = true;
                        if (args[k].ConsumeMark > e + 1 && (consumer == nullptr || args[k].ConsumeMark < consumerMark))
                        {
                            consumer = args[k].ConsumeContext;
                            consumerMark = args[k].ConsumeMark;
                        }
                    }
                    if (ownMove) continue;
                    // Spelled as consumed: `a`, `r.own`, `a[0]`.
                    std::string moved = consume.name == "this" && !consume.path.empty() ? consume.path
                        : consume.path.empty() || consume.path.front() == '['
                            ? consume.name + consume.path : consume.name + "." + consume.path;
                    std::erase(moved, '$');
                    refuseAt(consumer, std::format("use of moved variable '{}': an earlier argument "
                        "borrows it and a later argument of this call moves it", moved));
                    return;
                }
            }
        }
        for (size_t i = calleeIsMethod ? 1 : 0; i < count; ++i)
        {
            const NamedVariable& arg = args[i];
            // Only an explicit `move`: a bare owner handed to a sink stays readable until the call.
            if (arg.ConsumeContext == nullptr || !arg.IsExplicitMove)
                continue;
            places.clear();
            CollectArgumentPlaces(arg.ConsumeContext, true, false, false, places);
            if (places.size() != 1 || !places.front().path.empty()) continue;
            const NamedVariable* moved = FindLiveNamedVariable(places.front().name);
            if (moved == nullptr || !IsCoreUniqueType(moved->TypeAndValue.TypeName)) continue;
            const auto log = moveEventLog_.find(function);
            if (log == moveEventLog_.end()) continue;
            for (size_t e = arg.MoveEventMark; e < log->second.size(); ++e)
            {
                const movedf::Event& use = log->second[e];
                if (use.kind != movedf::EventKind::Use || use.name != places.front().name) continue;
                for (size_t j = 0; j < count; ++j)
                {
                    auto* later = args[j].ConsumeContext;
                    if (later == nullptr || later->getStart()->getTokenIndex()
                            <= arg.ConsumeContext->getStop()->getTokenIndex())
                        continue;
                    const std::pair<size_t, size_t> at{ use.line, use.col };
                    if (at < std::pair<size_t, size_t>{ later->getStart()->getLine(),
                                                        later->getStart()->getCharPositionInLine() }
                        || at > std::pair<size_t, size_t>{ later->getStop()->getLine(),
                                                           later->getStop()->getCharPositionInLine() })
                        continue;
                    currentLine = use.line;
                    currentColumn = use.col;
                    LogError(std::format("use of moved variable '{}'", use.name));
                    return;
                }
            }
        }
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::CheckConditionalMoveParamDiagnostics(
        const std::string& functionName, const TypeAndValue& param,
        const NamedVariable& arg)
{
        const auto borrowedArm = std::find_if(arg.ConditionalMoveSources.begin(),
            arg.ConditionalMoveSources.end(), [](const auto& source) {
                // `move` syntax cannot turn a proven borrowed arm into an owned sink source.
                return source.MoveParamSinkArgument && source.BorrowedPointer;
            });
        const bool paramIsMoveSink = param.IsMove
            || (!param.Pointer && !param.IsAlias && IsCoreUniqueType(param.TypeName));
        if (paramIsMoveSink && borrowedArm != arg.ConditionalMoveSources.end())
        {
            const bool directBorrowParam = IsFunctionParameter(borrowedArm->CallerName);
            const std::string borrowOrigin = borrowedArm->BorrowedOrigin;
            const bool copiedBorrow = !directBorrowParam && !borrowOrigin.empty()
                && IsFunctionParameter(borrowOrigin);
            if (borrowedArm->RootIsBorrowedThisField)
                LogBorrowedPointerMoveSinkError(
                    std::format("borrowed field '{}'", borrowedArm->CallerName),
                    param.VariableName, SpellFunctionSymbol(*this, functionName), "", false);
            else if (borrowedArm->BorrowedFromOwningLocal)
                LogOwningLocalCopyMoveSinkError(borrowedArm->CallerName, borrowOrigin,
                    param.VariableName, SpellFunctionSymbol(*this, functionName));
            else if (directBorrowParam || copiedBorrow)
            {
                const std::string sourceDescription = directBorrowParam
                    ? std::format("borrowed parameter '{}'", borrowedArm->CallerName)
                    : std::format("borrowed pointer '{}' (copied from parameter '{}')",
                        borrowedArm->CallerName.empty() ? borrowOrigin : borrowedArm->CallerName,
                        borrowOrigin);
                const std::string declaredName = directBorrowParam
                    ? borrowedArm->CallerName : borrowOrigin;
                LogBorrowedPointerMoveSinkError(sourceDescription, param.VariableName,
                    SpellFunctionSymbol(*this, functionName), declaredName);
            }
            else
            {
                std::string sourceName = borrowedArm->CallerName;
                if (!borrowedArm->FieldName.empty())
                    sourceName += (borrowedArm->FieldName.front() == '[' ? "" : ".")
                        + borrowedArm->FieldName;
                if (sourceName.empty()) sourceName = "expression";
                const std::string declaredName = borrowedArm->CallerName.empty()
                    ? sourceName : borrowedArm->CallerName;
                LogBorrowedPointerMoveSinkError(
                    std::format("borrowed value '{}'", sourceName), param.VariableName,
                    SpellFunctionSymbol(*this, functionName), declaredName);
            }
        }
        // `take(p ?? mk())` with an unowned `p`: the sink would free an object its owner still holds.
        else if (paramIsMoveSink && !arg.IsExplicitMove && JoinHasProvenBorrowedArm(arg.Primary))
            LogBorrowedPointerMoveSinkError("the borrowed left operand of '??'", param.VariableName,
                SpellFunctionSymbol(*this, functionName), "", false);
        const auto deferred = std::find_if(arg.ConditionalMoveSources.begin(),
            arg.ConditionalMoveSources.end(), [](const auto& source) {
                return !source.DeferredDiagnostic.empty();
            });
        if (deferred != arg.ConditionalMoveSources.end())
            LogErrorMessage("{}", { deferred->DeferredDiagnostic });
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::ApplyConditionalMoveParamSourceTransfer(
        const NamedVariable& arg, bool isOwningSink, bool paramIsMove,
        bool explicitFunctionMove, bool beforeCall)
{
        bool anyMoveParamCallArm = false;
        for (const auto& source : arg.ConditionalMoveSources)
            anyMoveParamCallArm = anyMoveParamCallArm
                || (source.MoveParamSinkArgument && !source.BorrowedPointer);
        if (arg.ConditionalMoveSources.empty()
            || !(isOwningSink || (paramIsMove && anyMoveParamCallArm)))
            return false;
        if (beforeCall)
            for (const auto& source : arg.ConditionalMoveSources)
            {
                if (!source.IsExplicitMove && !arg.IsExplicitMove
                    && !source.BorrowedPointer && !source.CallerName.empty()
                    && (isOwningSink || (paramIsMove && source.MoveParamSinkArgument)))
                {
                    NamedVariable sourceValue;
                    sourceValue.TypeAndValue = arg.TypeAndValue;
                    sourceValue.Storage = source.Storage;
                    sourceValue.CallerName = source.CallerName;
                    sourceValue.FieldPathRoot = source.CallerName;
                    sourceValue.FieldName = source.FieldName;
                    sourceValue.MovePathKey = source.MovePathKey;
                    sourceValue.MovePathHasDynamicIndex = source.MovePathHasDynamicIndex;
                    sourceValue.IsElementAccess = source.IsElementAccess;
                    sourceValue.IsStaticLocal = arg.IsStaticLocal;
                    sourceValue.FieldPathHasPointerDereference = arg.FieldPathHasPointerDereference;
                    sourceValue.FieldPathPointerFrameLocal = arg.FieldPathPointerFrameLocal;
                    sourceValue.RootIsBorrowedByValueParam = arg.RootIsBorrowedByValueParam;
                    sourceValue.RootIsAliasBorrowLocal = arg.RootIsAliasBorrowLocal;
                    sourceValue.PointsToBorrowedByValueParam = arg.PointsToBorrowedByValueParam;
                    sourceValue.IsBorrowed = arg.IsBorrowed;
                    sourceValue.BorrowedOrigin = arg.BorrowedOrigin;
                    sourceValue.IsUniqueFieldAlias = arg.IsUniqueFieldAlias;
                    const llvm::Value* sourceRoot = source.Storage;
                    for (int hop = 0; sourceRoot != nullptr && hop < 8; ++hop)
                    {
                        if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(sourceRoot))
                        { sourceRoot = gep->getPointerOperand(); continue; }
                        if (auto* bitcast = llvm::dyn_cast<llvm::BitCastOperator>(sourceRoot))
                        { sourceRoot = bitcast->getOperand(0); continue; }
                        break;
                    }
                    if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(sourceRoot))
                    {
                        const std::string localName = FindVariableNameByStorage(global);
                        const NamedVariable* rootBinding = FindVariableByStorage(global);
                        sourceValue.CallerName = localName.empty()
                            ? global->getName().str() : localName;
                        sourceValue.FieldPathRoot = sourceValue.CallerName;
                        if (rootBinding != nullptr)
                            sourceValue.IsStaticLocal = rootBinding->IsStaticLocal;
                    }
                    if (std::string error = ImplicitOutlivingOwnerConsumeError(sourceValue, false);
                        !error.empty())
                        LogError(error);
                }
            }
        const bool nullsThisFieldArm = std::any_of(arg.ConditionalMoveSources.begin(),
            arg.ConditionalMoveSources.end(), [&](const auto& source) {
                return source.RootIsBorrowedThisField
                    && (isOwningSink || (source.MoveParamSinkArgument && !source.BorrowedPointer));
            });
        if (beforeCall && nullsThisFieldArm)
        {
            const std::string error = ImplicitThisFieldConsumeError(arg, false);
            if (!error.empty())
            {
                if (arg.SourceExpressionContext != nullptr && contextualErrorReporter)
                    contextualErrorReporter(arg.SourceExpressionContext, error);
                else
                    LogError(error);
                return true;
            }
        }
        std::vector<llvm::Value*> deferredSourceSlots;
        if (beforeCall)
            for (const auto& source : arg.ConditionalMoveSources)
            {
                if (!source.MoveParamSinkArgument || source.BorrowedPointer
                    || source.DeferredSourceSlot == nullptr
                    || std::find(deferredSourceSlots.begin(), deferredSourceSlots.end(),
                        source.DeferredSourceSlot) != deferredSourceSlots.end())
                    continue;
                deferredSourceSlots.push_back(source.DeferredSourceSlot);
            }
        for (llvm::Value* deferredSlot : deferredSourceSlots)
        {
            for (const auto& source : arg.ConditionalMoveSources)
            {
                if (!source.MoveParamSinkArgument || source.BorrowedPointer
                    || source.DeferredSourceSlot != deferredSlot
                    || source.Storage == nullptr || source.ValueType == nullptr
                    || source.ArmBlock == nullptr
                    || cflat_llvm::GetTerminatorOrNull(source.ArmBlock) == nullptr)
                    continue;
                auto savedIP = builder->saveIP();
                builder->SetInsertPoint(source.ArmBlock->getTerminator());
                llvm::Value* sourceAddress = source.Storage;
                if (sourceAddress->getType() != builder->getPtrTy())
                    sourceAddress = builder->CreatePointerCast(sourceAddress, builder->getPtrTy());
                builder->CreateStore(sourceAddress, deferredSlot);
                builder->restoreIP(savedIP);
            }

            auto* pointerType = builder->getPtrTy();
            auto* selectedSource = builder->CreateLoad(pointerType, deferredSlot,
                "conditional.call.move.selected");
            const ConditionalMoveSource* selectedSourceShape = nullptr;
            for (const auto& source : arg.ConditionalMoveSources)
            {
                if (!source.MoveParamSinkArgument || source.BorrowedPointer
                    || source.DeferredSourceSlot != deferredSlot
                    || source.Storage == nullptr || source.ValueType == nullptr
                    || source.ArmBlock == nullptr
                    || cflat_llvm::GetTerminatorOrNull(source.ArmBlock) == nullptr)
                    continue;
                selectedSourceShape = &source;
                break;
            }
            if (selectedSourceShape != nullptr)
            {
                auto* selectedArm = builder->CreateICmpNE(selectedSource,
                    llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(pointerType)),
                    "conditional.call.move.has_source");
                auto* currentFunction = builder->GetInsertBlock()->getParent();
                auto* transferBlock = llvm::BasicBlock::Create(
                    *context, "conditional.call.move.transfer", currentFunction);
                auto* nextBlock = llvm::BasicBlock::Create(
                    *context, "conditional.call.move.continue", currentFunction);
                builder->CreateCondBr(selectedArm, transferBlock, nextBlock);
                builder->SetInsertPoint(transferBlock);
                auto* sourceSlotType = llvm::PointerType::getUnqual(selectedSourceShape->ValueType);
                auto* selectedSlot = builder->CreatePointerCast(selectedSource, sourceSlotType);
                builder->CreateStore(llvm::Constant::getNullValue(selectedSourceShape->ValueType),
                    selectedSlot);
                for (const auto& source : arg.ConditionalMoveSources)
                {
                    if (!source.MoveParamSinkArgument || source.BorrowedPointer
                        || source.DeferredSourceSlot != deferredSlot)
                        continue;
                    if (!source.NullKey.empty()) RecordNullSet(source.NullKey);
                    if (source.PointeeMove) RecordNullSet(source.CallerName, true);
                }
                builder->CreateBr(nextBlock);
                builder->SetInsertPoint(nextBlock);
            }
        }
        for (const auto& source : arg.ConditionalMoveSources)
        {
            if (!isOwningSink
                && (!source.MoveParamSinkArgument || source.BorrowedPointer))
                continue;
            if (beforeCall)
            {
                if (source.DeferredSourceSlot != nullptr) continue;
                if (source.Storage == nullptr || source.ValueType == nullptr
                    || source.ArmBlock == nullptr
                    || cflat_llvm::GetTerminatorOrNull(source.ArmBlock) == nullptr)
                    continue;
                auto savedIP = builder->saveIP();
                builder->SetInsertPoint(source.ArmBlock->getTerminator());
                builder->CreateStore(llvm::Constant::getNullValue(source.ValueType), source.Storage);
                if (!source.NullKey.empty()) RecordNullSet(source.NullKey);
                if (source.PointeeMove) RecordNullSet(source.CallerName, true);
                builder->restoreIP(savedIP);
            }
            else if (!source.CallerName.empty())
            {
                if (explicitFunctionMove) continue;
                if (!source.MovePathHasDynamicIndex && !source.MovePathKey.empty())
                    MarkVariableFieldMoved(source.CallerName, source.MovePathKey);
                else if (!source.FieldName.empty())
                    MarkVariableFieldMoved(source.CallerName, source.FieldName);
                else if (!source.IsElementAccess)
                    MarkVariableMoved(source.CallerName, source.PointeeMove);
            }
        }
        return true;
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::ApplyMoveParamTupleTransfer(
        const std::string& functionName, const TypeAndValue& param,
        const NamedVariable& value, bool beforeCall)
{
        if (value.IsTupleLiteral)
        {
            llvm::Type* tupleStorageType = value.Storage != nullptr
                && !value.TypeAndValue.TypeName.empty()
                ? GetType(value.TypeAndValue) : nullptr;
            if (beforeCall && tupleStorageType != nullptr && tupleStorageType->isStructTy())
                ZeroMovedSource(value.Storage, tupleStorageType);
            for (const auto& element : value.RareFields.get().TupleLiteralElements)
                ApplyMoveParamTupleTransfer(functionName, param, element, beforeCall);
            return;
        }
        if (value.MovableTempField && !value.TypeAndValue.Pointer
            && value.RarePtrs.get().MoveTempStructType != nullptr && value.RarePtrs.get().MoveTempStructAlloca != nullptr)
        {
            if (beforeCall)
                ClearMovableTempField(value.RarePtrs.get().MoveTempStructType, value.RarePtrs.get().MoveTempStructAlloca,
                    value.RarePtrs.get().MoveTempFieldIndex, GetType(value.TypeAndValue),
                    value.TernaryTempAlreadyRegistered);
            return;
        }
        if (!value.ConditionalMoveSources.empty())
        {
            if (beforeCall)
                CheckConditionalMoveParamDiagnostics(functionName, param, value);
            if (beforeCall)
            {
                if (std::string error = ImplicitOutlivingOwnerConsumeError(value, false);
                    !error.empty())
                    LogError(error);
            }
            ApplyConditionalMoveParamSourceTransfer(value, false, param.IsMove,
                value.IsExplicitMove, beforeCall);
            return;
        }
        if (value.TypeAndValue.Pointer || value.IsBorrowedOwningValue || value.IsBorrowed
            || value.TernaryTempAlreadyRegistered || value.FromOwningTempField)
            return;
        const std::string typeName = ResolveTypeAlias(value.TypeAndValue.TypeName);
        const bool isOwning = IsOwningValueType(typeName) || IsCoreUniqueType(typeName);
        llvm::Type* valueType = typeName.empty() ? nullptr : GetType(value.TypeAndValue);
        const bool isStruct = valueType != nullptr && valueType->isStructTy();
        if (!isOwning && !isStruct) return;
        const std::string sourceName = !value.CallerName.empty()
                ? value.CallerName.get()
                    : (!value.FieldPathRoot.empty() ? value.FieldPathRoot.get()
                : value.TypeAndValue.VariableName);
        const std::string movePath = FieldMoveKey(value);
        if (beforeCall)
        {
            if (isOwning)
            {
                if (std::string error = ImplicitThisFieldConsumeError(value, false);
                    !error.empty())
                {
                    if (value.SourceExpressionContext != nullptr && contextualErrorReporter)
                        contextualErrorReporter(value.SourceExpressionContext, error);
                    else
                        LogError(error);
                }
                if (!IsCoreUniqueType(typeName))
                    if (std::string error = ImplicitOutlivingOwnerConsumeError(value, false);
                        !error.empty())
                        LogError(error);
            }
            llvm::Value* storage = value.Storage;
            if (storage == nullptr && movePath.empty() && !value.IsElementAccess
                && !sourceName.empty())
                storage = FindVariableStorage(sourceName).Storage;
            if (storage != nullptr && isStruct)
                ZeroMovedSource(storage, valueType);
        }
        else if (!value.DeferMovedMark && !sourceName.empty())
        {
            if (!movePath.empty())
                MarkVariableFieldMoved(sourceName, movePath, value.Storage);
            else if (!value.IsElementAccess)
                MarkVariableMoved(sourceName, value.PointeeMove);
        }
}

void LLVMBackend::ApplyMoveParamTransfer(const std::string& functionName,
        const std::vector<TypeAndValue>& params, const std::vector<NamedVariable>& args,
        bool paramsCarryAllocAlign, bool calleeIsMethod, bool beforeCall, bool calleeIsCxx)
{
        // A moved field or element also marks its root variable below: keep only the exact place.
        llvm::SaveAndRestore<std::vector<std::string>> fieldRoots(consumedFieldRoots_, {});
        if (!beforeCall) NoteCallArgumentConsumes(params, args);
        if (beforeCall && argumentBindings_ != nullptr)
            for (size_t i = 0; i < args.size(); ++i)   // past params: variadic, borrowed
                argumentBindings_->Note(args[i].SourceExpressionContext, args[i].Storage, i < params.size()
                    && (params[i].IsMove || params[i].IsOwningSink || params[i].IsUnique
                        || params[i].IsInterfaceSink || params[i].IsConsumeInferredSink));
        if (beforeCall)
        {
            CheckDuplicateMoveParamSources(params, args);
            CheckConsumedCallArguments(params, args, calleeIsMethod);
            RegisterOwnedStringRvalueArguments(args);
        }
        auto argumentType = [&](const NamedVariable& arg) -> const TypeAndValue& {
                return arg.HasOriginalArgumentType ? arg.OriginalArgumentType.get() : arg.TypeAndValue;
        };
        auto isFunctionValue = [&](const TypeAndValue& type) { return IsFunctionValueType(type); };
        auto isThinFunctionValue = [&](const TypeAndValue& type) {
            if (type.IsFunctionPointer || type.TypeName == "__c_fn_ptr") return type.IsThinFnPtr();
            const auto* encoded = GetEncodedClosureType(type.TypeName);
            return encoded != nullptr && encoded->IsThinFnPtr();
        };
        auto isPointeeMove = [](const NamedVariable& arg) {
            return arg.PointeeMove;
        };
        // A ternary whose taken arm is an explicit move (`k ? (T)(move b) : f()`) defers its source
        // marks to the call hand-off; rvalue-ref and by-value C++ sinks both consume them here.
        auto markConditionalMoveSources = [&](const NamedVariable& arg) {
            for (const auto& source : arg.ConditionalMoveSources)
            {
                if (!source.MoveParamSinkArgument || !source.IsExplicitMove
                    || source.CallerName.empty()) continue;
                if (!source.MovePathKey.empty())
                    MarkVariableFieldMoved(source.CallerName, source.MovePathKey);
                else if (!source.IsElementAccess && !IsExplicitMoveExemptCxxVariable(source.CallerName))
                    MarkVariableMoved(source.CallerName, source.PointeeMove);
            }
        };
        // An implicit consume of a field of the borrowed receiver `this` is refused at the point
        // the source slot would be cleared (T447). True when reported.
        auto reportThisFieldConsume = [&](const NamedVariable& arg) {
            const std::string error = ImplicitThisFieldConsumeError(arg, false);
            if (error.empty()) return false;
            if (arg.SourceExpressionContext != nullptr && contextualErrorReporter)
                contextualErrorReporter(arg.SourceExpressionContext, error);
            else
                LogError(error);
            return true;
        };
        for (size_t i = 0; i < params.size() && i < args.size(); i++)
        {
            if (params[i].IsMove && !params[i].Pointer && !params[i].IsAlias
                && args[i].IsTupleLiteral)
                ApplyMoveParamTupleTransfer(functionName, params[i], args[i], beforeCall);
            const auto& movedArgType = argumentType(args[i]);
            const bool explicitFunctionMove = args[i].IsExplicitMove
                && isFunctionValue(movedArgType);
            // Only a by-value sink takes the value. A reference sink (C++ T&&/T&, or a forwarded
            // function-pointer slot) keeps the source: the callee binds the slot, and may consume it.
            if (explicitFunctionMove)
            {
                // Null once, before the call: a store after it would overwrite a callee's reseat.
                if (beforeCall) NullExplicitFunctionMoveToValue(params[i], args[i]);
                if (isThinFunctionValue(movedArgType)) continue;
            }
            // C++ class by-value transfer constructs a separate parameter object. The source
            // remains a live moved-from object, so never zero its storage like a CFlat sink.
            if (!params[i].Pointer && !params[i].IsAlias
                && (IsForeignNontrivialCxxClass(params[i].TypeName)
                    || HasForeignNontrivialCxxField(params[i].TypeName)))
            {
                if (!beforeCall && (params[i].IsMove || args[i].IsExplicitMove))
                {
                    std::string movedName = args[i].CallerName.empty()
                ? args[i].TypeAndValue.VariableName : args[i].CallerName.get();
                    const std::string movePath = FieldMoveKey(args[i]);
                    const bool cxxUniqueOwner = IsCxxUniquePtrPointee(
                        CxxUniquePtrPointee(params[i].TypeName));
                    // A lowered CFlat struct is marked moved only by a `move` parameter, like the plain
                    // struct sink (diagnostic only: storage not zeroed); a copy param keeps it readable.
                    const bool loweredStructMoveSink = !IsForeignNontrivialCxxClass(params[i].TypeName)
                        && params[i].IsMove && !args[i].DeferMovedMark;
                    // RULING (B15): an explicit `move` of an imported C++ class leaves it live
                    // (readable, assignable, destroyed at scope exit); only implicit consumes mark.
                    const bool explicitCxxMove = args[i].IsExplicitMove
                        && IsExplicitMoveExemptCxxClass(params[i].TypeName);
                    if ((IsForeignNontrivialCxxClass(params[i].TypeName) || loweredStructMoveSink)
                        && !movedName.empty())
                    {
                        if (!movePath.empty()) MarkVariableFieldMoved(movedName, movePath);
                        else if (!args[i].IsElementAccess && cxxUniqueOwner)
                            MarkVariableExplicitlyMovedNull(movedName);
                        else if (!args[i].IsElementAccess && !explicitCxxMove)
                            MarkVariableMoved(movedName, isPointeeMove(args[i]));
                    }
                }
                if (!beforeCall) markConditionalMoveSources(args[i]);
                continue;
            }
            std::string sourceName = args[i].CallerName;
            const std::string movePath = FieldMoveKey(args[i]);
            const std::string fieldRootName = sourceName.empty()
                    ? !args[i].FieldPathRoot.empty() ? args[i].FieldPathRoot.get()
                        : args[i].TypeAndValue.Rare.get().ParentVariableName
                : sourceName;
            const bool wholeBindingSource = !args[i].IsElementAccess
                && args[i].FieldName.empty() && args[i].OwningStructName.empty();
            if (sourceName.empty() && movePath.empty())
                sourceName = args[i].TypeAndValue.VariableName;
            if (beforeCall)
                CheckConditionalMoveParamDiagnostics(functionName, params[i], args[i]);
            // A ternary result carries no explicit-move flag of its own; its taken arm does.
            if (!beforeCall && params[i].IsRvalueRef && !args[i].IsExplicitMove
                && !args[i].ConditionalMoveSources.empty())
            {
                markConditionalMoveSources(args[i]);
                continue;
            }
            // CXXCALL2: a C++ member's implicit object binds the object itself, so a `move x`
            // receiver moves nothing at run time; like a `T&&` bind it is only marked moved.
            const NamedVariable* receiverObject = calleeIsCxx && calleeIsMethod && i == 0
                && params[i].Pointer && !params[i].IsAlias && args[i].IsExplicitMove
                ? FindVariableByStorage(args[i].Primary) : nullptr;
            const bool cxxReceiverBind = receiverObject != nullptr && !receiverObject->TypeAndValue.Pointer;
            // An explicit `move` of an imported C++ class value (not the receiver) leaves it live.
            const bool explicitCxxClassSource = !(calleeIsMethod && i == 0)
                && !args[i].IsElementAccess && !argumentType(args[i]).Pointer
                && IsExplicitMoveExemptCxxClass(argumentType(args[i]).TypeName);
            if ((params[i].IsRvalueRef || cxxReceiverBind) && args[i].IsExplicitMove)
            {
                // C++ move construction consumes the source only at compile time. The moved-from
                // object remains alive, so do not zero its storage or retire its destructor.
                if (!beforeCall)
                {
                    if (!sourceName.empty() && !movePath.empty())
                    {
                        if (!explicitFunctionMove)
                            MarkVariableFieldMoved(sourceName, movePath);
                    }
                    // DBMOVE: a non-owning raw pointer moved into a `T*&&` stays readable (clang).
                    // The method receiver (`this` pointer) is not such an argument: it still marks.
                    // RULING (B15): an explicit `move` of an imported C++ class value is not marked.
                    else if (!sourceName.empty() && !args[i].IsElementAccess
                        && !explicitFunctionMove && !explicitCxxClassSource
                        && !(IsCxxMovedBorrowedPointerObject(args[i]) && !(calleeIsMethod && i == 0)))
                        MarkVariableMoved(sourceName, isPointeeMove(args[i]));
                    markConditionalMoveSources(args[i]);
                }
                continue;
            }
            if (!beforeCall)
                RejectOwningTempUniqueFieldIntoSinkParam(functionName, params[i], args[i]);
            // A plain by-value parameter the callee body unconditionally moves is a synthesized
            // move sink too - but only when the concrete type owns a resource AND the matched arg
            // is itself an OWNER (not a borrow/alias). A borrow arg has nothing to transfer, so
            // nulling it would orphan a value the caller still needs.
            // A fat closure (Lambda<...>) is an OWNING VALUE like string: it owns its captured env.
            // Admit __closure_fat_ptr and any encoded closure element type; a thin C fn ptr owns
            // nothing and never reaches here as a sink (ParamIsOwningSinkEligible rejects it).
            const bool paramOwningValue = IsOwningValueOrClosureType(params[i].TypeName);
            bool paramOwnsResource = paramOwningValue || IsCoreUniqueType(params[i].TypeName);
            bool foreignCxxPointerSink = calleeIsCxx && args[i].IsExplicitMove
                && params[i].Pointer && !params[i].IsAlias
                && !params[i].IsRvalueRef && !params[i].IsCxxRefToPointer
                && !params[i].CxxConstRef();
            bool inferredSinkConsumes = params[i].IsConsumeInferredSink
                && OwningSinkConsumesConcrete(params[i]);
            // A borrow/alias arg has no ownership to transfer - nulling it would orphan a value
            // the caller still relies on.
            bool argIsBorrow = args[i].IsBorrowed || args[i].IsAliasBorrow
                || args[i].BorrowsOwnedString || args[i].BorrowsOwnedElement
                || args[i].TypeAndValue.IsAlias;
            // A named local of an owning VALUE type is itself an owner (a by-value borrow is
            // excluded above, and a moved-from read is caught by the use-after-move machinery).
            // A closure arg is an owner either as a named closure local (CallerName + owning param)
            // or as a freshly-lowered lambda RVALUE TEMP (no CallerName, tracked in the pending
            // closure-temp set); consuming the temp transfers its env into the slot.
            bool argIsOwner = !argIsBorrow
                && (args[i].IsOwning || args[i].IsOwningString || args[i].IsOwningStruct
                    || IsVariableOwning(sourceName) || IsVariableOwningString(sourceName)
                    || IsOwnedClosureTemp(args[i].Primary)
                    || IsPendingOwnedStringTemp(args[i].Primary)
                    || std::any_of(args[i].ConditionalMoveSources.begin(),
                        args[i].ConditionalMoveSources.end(), [](const auto& source) {
                            return !source.BorrowedPointer;
                        })
                    || IsCoreUniqueType(args[i].TypeAndValue.TypeName)
                    || (!sourceName.empty() && paramOwnsResource));
            bool forcedOperatorConsume = args[i].ForceOperatorConsume && argIsOwner && paramOwnsResource;
            bool sinkConsumes = OwningSinkConsumesConcrete(params[i]) || inferredSinkConsumes;
            bool isOwningSink = (sinkConsumes || foreignCxxPointerSink || forcedOperatorConsume
                    || (!params[i].Pointer && !params[i].IsAlias
                        && IsCoreUniqueType(params[i].TypeName)))
                && argIsOwner && (paramOwnsResource || foreignCxxPointerSink);
            const bool sourceIsOwning = args[i].TypeAndValue.IsUnique
                || IsCoreUniqueType(args[i].TypeAndValue.TypeName)
                || (!args[i].TypeAndValue.Pointer
                    && (args[i].TypeAndValue.TypeName == params[i].TypeName
                        ? paramOwningValue : IsOwningValueOrClosureType(args[i].TypeAndValue.TypeName)))
                || args[i].IsOwning || args[i].IsOwningString || args[i].IsOwningStruct;
            const bool sourceBindingOwns = sourceIsOwning
                || (!sourceName.empty() && IsVariableOwning(sourceName));
            const bool paramConsumesSource = params[i].IsMove
                || (!params[i].Pointer && !params[i].IsAlias
                    && IsCoreUniqueType(params[i].TypeName))
                || params[i].IsOwningSink || sinkConsumes || forcedOperatorConsume;
            // Dynamic-index moves stay untracked and keep their pre-T367 call behavior.
            if (beforeCall && paramConsumesSource && sourceIsOwning
                && !args[i].MovePathHasDynamicIndex)
                if (std::string error = ImplicitOutlivingOwnerConsumeError(args[i], false);
                    !error.empty())
                    LogError(error);
            // Ownership-laundering guard: the arg is a value this function only BORROWS (a plain
            // by-value owning-value param of the current function) but the callee's param CONSUMES
            // it (a sink / `move` / unique). Transferring would null this function's alias while the
            // TRUE owner (a caller further up) still frees the resource - a silent double-free.
            bool paramConsumesOwningValue = paramOwnsResource
                && (params[i].IsMove
                || (!params[i].Pointer && !params[i].IsAlias
                        && IsCoreUniqueType(params[i].TypeName))
                || sinkConsumes || forcedOperatorConsume);
            // The core unique<T> wrapper is a compiler-generated bridge; the outer store owns its diagnostic.
            const bool coreUniqueWrapperCall = IsCoreUniqueType(functionName);
            if (paramConsumesOwningValue && !coreUniqueWrapperCall)
                if (const auto* join = FindUniqueFieldReadJoin(args[i].Primary))
                    for (const auto& source : join->Sources)
                    {
                        const auto& field = source.Variable;
                        if (!field.RootIsBorrowedByValueParam || field.FieldName.empty()) continue;
                        const std::string borrowedSource = field.FieldPathRoot.empty()
                ? field.TypeAndValue.VariableName : field.FieldPathRoot.get();
                        LogError(std::format(
                            "call to '{}': parameter '{}' takes over the value and frees it later, but "
                            "this function only uses it ('{}' is a parameter that takes a copy, so the "
                            "calling code keeps ownership). Accept the parameter as a parameter that "
                            "takes over the value (move it in the body), or pass a copy with 'copy()'.",
                            SpellFunctionSymbol(*this, functionName), params[i].VariableName,
                            borrowedSource));
                    }
            if (paramConsumesOwningValue && !coreUniqueWrapperCall)
                for (const auto& source : args[i].ConditionalMoveSources)
                    if (!source.FieldName.empty()
                        && IsVariableBorrowedOwningValue(source.CallerName))
                        LogError(std::format(
                            "call to '{}': parameter '{}' takes over the value and frees it later, but "
                            "this function only uses it ('{}' is a parameter that takes a copy, so the "
                            "calling code keeps ownership). Accept the parameter as a parameter that "
                            "takes over the value (move it in the body), or pass a copy with 'copy()'.",
                            SpellFunctionSymbol(*this, functionName), params[i].VariableName,
                            source.CallerName));
            // A `?:` arm that names a by-value owning parameter is refused as a plain argument is:
            // the joined value must not launder the borrow past the consume check below.
            // The join copies a `string` or closure arm: only a struct / list value shares its heap.
            if (beforeCall && paramConsumesOwningValue && !coreUniqueWrapperCall && args[i].CallerName.empty()
                && args[i].ConsumeContext != nullptr && ResolveTypeAlias(params[i].TypeName) != "string"
                && IsDataStructure(params[i].TypeName) && !params[i].IsFunctionPointer
                && GetEncodedClosureType(params[i].TypeName) == nullptr)
            {
                std::vector<ArgumentPlace> places;
                CollectArgumentPlaces(args[i].ConsumeContext, false, false, false, places);
                for (const auto& place : places)
                    if (place.path.empty() && !place.address && IsVariableBorrowedOwningValue(place.name))
                    {
                        LogErrorMessage(
                            "call to '{}': parameter '{}' takes ownership of a value this function only "
                            "borrows ('{}' is a by-value parameter, so the caller keeps ownership). Accept "
                            "the parameter as a sink ({} it in the body), or pass a copy with '{}'.",
                            { SpellFunctionSymbol(*this, functionName), params[i].VariableName,
                              place.name, "move", "copy()" });
                        break;
                    }
            }
            if (paramConsumesOwningValue && args[i].IsTupleLiteral)
            {
                auto findBorrowedTupleParam = [&](auto&& self, const NamedVariable& value) -> std::string {
                    if (value.IsBorrowedOwningValue
                        || (!value.CallerName.empty()
                            && IsVariableBorrowedOwningValue(value.CallerName)))
                return !value.CallerName.empty() ? value.CallerName.get()
                            : value.TypeAndValue.VariableName;
                    if (!value.IsTupleLiteral) return {};
                    for (const auto& element : value.RareFields.get().TupleLiteralElements)
                        if (std::string source = self(self, element); !source.empty())
                            return source;
                    return {};
                };
                if (std::string borrowedSource = findBorrowedTupleParam(findBorrowedTupleParam, args[i]);
                    !borrowedSource.empty())
                    LogError(std::format(
                        "call to '{}': parameter '{}' takes over the value and frees it later, but "
                        "this function only uses it ('{}' is a parameter that takes a copy, so the "
                        "calling code keeps ownership). Accept the parameter as a parameter that "
                        "takes over the value (move it in the body), or pass a copy with 'copy()'.",
                        SpellFunctionSymbol(*this, functionName), params[i].VariableName, borrowedSource));
            }
            if (paramConsumesOwningValue
                && IsVariableBorrowedOwningValue(sourceName))
            {
                LogErrorMessage(
                    "call to '{}': parameter '{}' takes ownership of a value this function only "
                    "borrows ('{}' is a by-value parameter, so the caller keeps ownership). Accept "
                    "the parameter as a sink ({} it in the body), or pass a copy with '{}'.",
                    { SpellFunctionSymbol(*this, functionName), params[i].VariableName, sourceName,
                      "move", "copy()" });
                continue;
            }
            // A `unique`-typed parameter is a synthesized move sink: the callee owns and frees it,
            // so the caller's source must be nulled exactly as for an explicit `move` param.
            // Without this, `list<unique T*>::add(T value)` leaves the caller owning too.
            // An explicit `move` into the element slot of a BORROWING container (bare
            // `list<T*>` and friends) is a real transfer: the container becomes the only handle,
            // so the caller's local must be nulled exactly as a declared `move` param nulls it.
            // Without this the source would still free at scope exit and the element dangle -
            // which is the very thing the `move` was written to prevent.
            bool movesIntoBorrowingElement = args[i].IsExplicitMove && !argIsBorrow
                && args[i].TypeAndValue.Pointer
                && IsBorrowingContainerElementSink(functionName, params, i, calleeIsMethod)
                && (args[i].IsOwning || IsVariableOwning(sourceName));
            if (params[i].IsMove
                || (!params[i].Pointer && !params[i].IsAlias
                    && IsCoreUniqueType(params[i].TypeName))
                || isOwningSink
                || inferredSinkConsumes
                || movesIntoBorrowingElement)
            {
                // A `move` param takes ownership and frees the block itself. The allocation alignment
                // of an over-aligned `new T[n]` is not in the element type, so the callee can recover
                // it only when the PARAMETER declares the same `alignas(_, N)` clause. A matching clause
                // is allowed; a missing/mismatched one would free the block wrong and corrupt the heap.
                // Alignment carried by the TYPE is not tagged and passes through freely.
                // A `unique<T, N>` parameter carries its allocation alignment in the TYPE, so
                // type identity already enforces agreement and the wrapper VALUE has no tracked
                // block alignment to compare against.
                const bool coreUniqueWrapperParam = !params[i].Pointer
                    && IsCoreUniqueType(params[i].TypeName);
                const bool argIsNull = args[i].Primary != nullptr
                    && llvm::isa<llvm::ConstantPointerNull>(args[i].Primary);
                uint64_t argTypeAlignment = 0;
                if (args[i].TypeAndValue.Pointer && !args[i].TypeAndValue.ElemPointer
                    && !args[i].TypeAndValue.TypeName.empty()
                    && !args[i].TypeAndValue.IsFunctionPointer
                    && args[i].TypeAndValue.TypeName != "__c_fn_ptr"
                    && args[i].TypeAndValue.TypeName != "__closure_fat_ptr")
                {
                    TypeAndValue argType{ .TypeName = args[i].TypeAndValue.TypeName };
                    llvm::Type* type = GetType(argType);
                    if (type != nullptr && type->isSized())
                        argTypeAlignment = GetEffectiveAlignmentForType(argType.TypeName, type);
                }
                const uint64_t sourceAllocAlignment = std::max({ args[i].AllocAlignment,
                    args[i].TypeAndValue.AllocAlignValue,
                    args[i].TypeAndValue.NewAllocAlignment });
                const uint64_t effectiveArgAlignment = std::max(argTypeAlignment,
                    sourceAllocAlignment);
                const bool hasTypeAlignment = argTypeAlignment > kDefaultNewAlign;
                const bool alignmentMismatch = params[i].AllocAlignValue > kDefaultNewAlign
                    ? effectiveArgAlignment < params[i].AllocAlignValue
                    : sourceAllocAlignment > kDefaultNewAlign && !hasTypeAlignment
                        && sourceAllocAlignment != params[i].AllocAlignValue;
                if (!beforeCall && paramsCarryAllocAlign
                    && !coreUniqueWrapperParam
                    && !argIsNull
                    && alignmentMismatch)
                {
                    if (params[i].AllocAlignValue == 0)
                        LogErrorMessage(
                            "cannot move the over-aligned buffer '{}' ('{}') into the '{}' "
                            "parameter of '{}': that alignment is a property of the allocation, not of the type, so "
                            "the callee cannot recover it. Declare the parameter '{}' so the block "
                            "alignment is recorded, or over-align the element TYPE instead.",
                            { sourceName.empty() ? SpellType(*this, args[i].TypeAndValue) : sourceName,
                              std::format("new T[n] alignas(0, {})", sourceAllocAlignment), "move",
                              SpellFunctionSymbol(*this, functionName),
                              std::format("alignas(0, {})", sourceAllocAlignment) });
                    else
                    {
                        // A core `unique<T, N>` receiver reaches this check through its own
                        // constructor, so naming a 'move' parameter the user never wrote is wrong.
                        std::string calleeSpelling = SpellFunctionSymbol(*this, functionName);
                        if (IsCoreUniqueType(functionName))
                        {
                            const std::string allocationDescription =
                                argTypeAlignment > kDefaultNewAlign
                                    && effectiveArgAlignment == argTypeAlignment
                                    ? std::format("{}, the alignment of its type '{}'",
                                    argTypeAlignment,
                                    DisplayTypeNameForDiagnostic(args[i].TypeAndValue.TypeName))
                                : effectiveArgAlignment == 0
                                    ? std::string("ordinary alignment")
                                    : std::format("'alignas(0, {})'", effectiveArgAlignment);
                            LogErrorMessage(
                                "alignment mismatch initializing '{}': the declared type allocates at {}, but the "
                                "value was allocated {}. "
                                "Allocate the value with the matching 'alignas(0, {})' "
                                "clause, or declare the receiver with the alignment the value already has.",
                                { calleeSpelling, std::to_string(params[i].AllocAlignValue),
                                  allocationDescription,
                                  std::to_string(params[i].AllocAlignValue) });
                        }
                        else
                            LogErrorMessage(
                                "alignment mismatch moving into the 'move' parameter of '{}': the parameter is declared "
                                "'alignas(0, {})' but the argument was allocated 'alignas(0, {})'. The two must agree "
                                "so the callee frees with the correct alignment.",
                                { calleeSpelling, std::to_string(params[i].AllocAlignValue),
                                  std::to_string(args[i].AllocAlignment) });
                    }
                }

                // The pass after the call drops these from the temp lists; an unwind out of
                // the call itself must already treat them as the callee's.
                if (beforeCall && args[i].Primary != nullptr)
                    moveTransferConsumedTemps_.push_back(args[i].Primary);
                if (!beforeCall)
                {
                    // A `move string` argument transfers ownership to the callee, which frees
                    // it on return. If the argument is an unnamed owned-string temporary (e.g.
                    // a chained-concat result passed directly), drop it from the end-of-
                    // expression cleanup list so it is not also freed by the caller.
                    if (params[i].TypeName == "string")
                        UnregisterOwnedStringTemp(args[i].Primary);
                    // A `move` closure argument (fat Lambda<T> or an encoded closure element type, gap a)
                    // transfers env ownership to the callee. Drop the unnamed lambda temp from the end-
                    // of-expression closure cleanup so it is not also freed by the caller (double-free).
                    else if (params[i].TypeName == "__closure_fat_ptr"
                             || IsEncodedClosureType(params[i].TypeName))
                        UnregisterOwnedClosureTemp(args[i].Primary);

                    // Invariant guard: a sink parameter owns its argument, so no caller-side
                    // end-of-expression free may remain registered for it.
                    UnregisterOwnedPtrTemp(args[i].Primary, /*throughPhis*/ true);
                }

                // An interface fat-ptr param built from a caller STRUCT VALUE points AT the caller's
                // alloca, so zeroing that alloca would corrupt the data the callee sees - keep it a
                // borrow. A POINTER argument is different: the fat ptr carries the pointer VALUE, so
                // boxing an owning pointer into a `move` interface param transfers ownership (like
                // `IFace x = ptr`). Its source must be nulled, or the local is freed at scope exit
                // while the callee (e.g. list<IFace>) still holds it - a double free.
                bool isInterfaceBorrow = params[i].IsFatInterfaceValue()
                    && !args[i].TypeAndValue.Pointer && !IsCoreUniqueToImplementor(args[i], params[i]);
                // When the arg expression went through a cast (or similar), args[i].Storage
                // may be cleared even though CallerName still names the original owning variable.
                // Look up the source by name so we still null its alloca and prevent a double-free.
                llvm::Value* srcStorage = args[i].Storage;
                llvm::Type*  srcBaseTy  = args[i].BaseType;
                bool isFieldAccess = !movePath.empty();
                // The CallerName fallback resolves the BASE variable's storage; do NOT use it
                // for a field access or it would null the base pointer instead of the field.
                // A field access already carries its own (GEP) Storage.
                if (srcStorage == nullptr && !isFieldAccess && wholeBindingSource
                    && !sourceName.empty())
                {
                    auto ref = FindVariableStorage(sourceName);
                    srcStorage = ref.Storage;
                    if (srcBaseTy == nullptr) srcBaseTy = ref.BaseType;
                }

                // `p?.w` hands over the FIELD's owner, never `p`: empty that slot (a dummy when p is null).
                auto* chainSlot = llvm::dyn_cast_or_null<llvm::PHINode>(
                    args[i].RarePtrs.get().NullConditionalBorrowStorage);
                const bool chainUniqueField = chainSlot != nullptr && args[i].Storage == nullptr
                    && IsCoreUniqueType(args[i].TypeAndValue.TypeName) && paramConsumesSource;
                if (chainUniqueField)
                {
                    auto* dummy = AllocaAtEntry(GetType(args[i].TypeAndValue), nullptr, "nc.moved.none");
                    srcStorage = builder->CreateSelect(builder->CreateIsNull(chainSlot), dummy, chainSlot);
                    srcBaseTy = dummy->getAllocatedType();
                    isFieldAccess = true;
                }

                if (ApplyConditionalMoveParamSourceTransfer(args[i], isOwningSink,
                    params[i].IsMove, explicitFunctionMove, beforeCall))
                    continue;

                const NamedVariable* adopter = params[i].IsFatInterfaceValue() && args[i].Storage != nullptr
                    ? FindVariableByStorage(args[i].Storage) : nullptr;
                const bool ownsBox = args[i].IsOwning || IsVariableOwning(sourceName)
                    || (adopter != nullptr && adopter->AdoptedInterfaceBox);
                if (beforeCall)
                {
                    // A unique<T> wrapper releases its pointee while lowering the raw-pointer
                    // argument. Do not clear the wrapper before that release call runs.
                    if (foreignCxxPointerSink && !args[i].TypeAndValue.Pointer)
                        continue;
                    // BORROWSINK: a moved non-owning local or global pointer transfers no ownership,
                    // so its slot stays as it is. A source with no name, or an implicit-this field,
                    // is never proven borrowed: its slot is nulled like any owner's.
                    const bool bareImplicitField = !isFieldAccess && NamesImplicitThisField(sourceName);
                    if (foreignCxxPointerSink && args[i].TypeAndValue.Pointer && !args[i].IsOwning
                        && !sourceName.empty() && !IsVariableOwning(sourceName) && !isFieldAccess && !bareImplicitField
                        && args[i].FieldName.empty() && args[i].OwningStructName.empty()
                        && !args[i].IsElementAccess)
                        continue;
                    // A movable owning field has no standalone Storage; clear its recorded parent
                    // slot so the temporary's full-expression cleanup skips the transferred field.
                    if (args[i].MovableTempField && !args[i].TypeAndValue.Pointer
                        && args[i].RarePtrs.get().MoveTempStructType != nullptr
                        && args[i].RarePtrs.get().MoveTempStructAlloca != nullptr)
                    {
                        ClearMovableTempField(args[i].RarePtrs.get().MoveTempStructType,
                            args[i].RarePtrs.get().MoveTempStructAlloca, args[i].RarePtrs.get().MoveTempFieldIndex,
                            GetType(args[i].TypeAndValue), args[i].TernaryTempAlreadyRegistered);
                        continue;
                    }
                    // The source slot is cleared below: that is the consume a this-field refuses.
                    const bool nullsFatData = params[i].IsFatInterfaceValue()
                        && args[i].TypeAndValue.IsFatInterfaceValue()
                        && ownsBox
                        && srcStorage != nullptr;
                    const bool nullsSlot = srcStorage != nullptr && !isInterfaceBorrow
                        && (llvm::isa_and_nonnull<llvm::PointerType>(srcBaseTy)
                            || (params[i].TypeName == "string" && args[i].IsOwningString)
                            || llvm::isa_and_nonnull<llvm::StructType>(srcBaseTy));
                    if ((nullsFatData || nullsSlot) && sourceIsOwning
                        && reportThisFieldConsume(args[i]))
                        continue;
                    // Clear the source before the callee can observe or reseat an aliased slot.
                    if (nullsFatData)
                    {
                        auto* dataField = builder->CreateStructGEP(GetFatPtrType(), srcStorage, 1);
                        builder->CreateStore(
                            llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(builder->getInt8Ty())), dataField);
                    }
                    if (srcStorage != nullptr && !isInterfaceBorrow)
                    {
                        if (auto* ptrTy = llvm::dyn_cast_or_null<llvm::PointerType>(srcBaseTy))
                        {
                            if (params[i].IsMove && sourceBindingOwns)
                                RecordMoveOwnerLoopSink(args[i], functionName,
                                    params[i].VariableName);
                            builder->CreateStore(llvm::ConstantPointerNull::get(ptrTy), srcStorage);
                            if (sourceBindingOwns && wholeBindingSource
                                && !sourceName.empty())
                                ClearOwnFlag(sourceName);
                            if (auto* sourceLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(
                                    args[i].Primary);
                                sourceLoad != nullptr && sourceLoad->getPointerOperand() == srcStorage)
                                NoteOwnSlotLeavingLoad(sourceLoad);
                            // A field or element slot holds one scalar; only a whole binding owns a count.
                            if (args[i].FieldName.empty() && args[i].OwningStructName.empty()
                                && !args[i].IsElementAccess)
                                StoreRawArrayLength(args[i], nullptr);
                            if (!isFieldAccess && wholeBindingSource)
                                SetOwnMoveOrigin(srcStorage, currentLine, currentColumn);
                        }
                        else if (params[i].TypeName == "string" && args[i].IsOwningString)
                        {
                            auto* strTy = llvm::StructType::getTypeByName(*context, "string");
                            // The length goes too: a borrowing closure or a pointer still reads this slot.
                            if (strTy)
                                builder->CreateStore(llvm::ConstantAggregateZero::get(strTy), srcStorage);
                        }
                        else if (auto* stTy = llvm::dyn_cast_or_null<llvm::StructType>(srcBaseTy))
                        {
                            builder->CreateStore(llvm::ConstantAggregateZero::get(stTy), srcStorage);
                        }
                        else if (srcBaseTy == nullptr && params[i].TypeName != "string"
                            && !args[i].IsTupleLiteral)
                        {
                            LogErrorMessage(
                                "call to '{}': 'move' argument {} has no resolved type, so its source "
                                "storage cannot be cleared",
                                { SpellFunctionSymbol(*this, functionName), std::to_string(i) });
                        }
                    }
                    continue;
                }

                // An OWNING interface VALUE arg (an owning `unique IShape` local) moved into a
                // move interface param transfers ownership: null the source fat-ptr's data field so
                // its scope-exit teardown sees null and no-ops, else callee and source double-free.
                // Raw struct-value boxes are rejected at the call site, so only a real interface
                // value reaches here; the owning check keeps a borrow source untouched.
                if (params[i].IsFatInterfaceValue()
                    && args[i].TypeAndValue.IsFatInterfaceValue()
                    && ownsBox
                    && srcStorage != nullptr)
                {
                    if (!args[i].DeferMovedMark && !sourceName.empty() && !isFieldAccess
                        && wholeBindingSource && !chainUniqueField)
                    {
                        if (!explicitFunctionMove)
                            MarkVariableMoved(sourceName, isPointeeMove(args[i]));
                    }
                }
                // Compile-time: mark the caller's storage as moved so subsequent reads are rejected.
                // Covers pointer, owning-string, and struct move params - all cases where caller storage was zeroed.
                // Moving a FIELD (`node->left`) marks only that field, not the whole base variable.
                if (!args[i].DeferMovedMark && !fieldRootName.empty() && srcStorage != nullptr &&
                    !isInterfaceBorrow && srcBaseTy != nullptr && !chainUniqueField)
                {
                    bool isPtr = llvm::isa<llvm::PointerType>(srcBaseTy);
                    bool isOwningStr = params[i].TypeName == "string" && args[i].IsOwningString;
                    bool isStruct = llvm::isa<llvm::StructType>(srcBaseTy);
                    if (isPtr || isOwningStr || isStruct)
                    {
                        if (explicitFunctionMove)
                            continue;
                        if (isFieldAccess)
                        {
                            if (!sourceName.empty())
                                MarkVariableFieldMoved(fieldRootName, movePath, srcStorage);
                        }
                        else if (wholeBindingSource && !sourceName.empty())
                            MarkVariableMoved(sourceName, isPointeeMove(args[i]));
                    }
                }
            }

            // The unique<T> raw-pointer adapter already released and nulled the holder before
            // this call. Retire its source here so later reads use the normal moved-value error.
            if (!beforeCall && foreignCxxPointerSink && !args[i].TypeAndValue.Pointer
                && IsCoreUniqueType(args[i].TypeAndValue.TypeName)
                && args[i].IsExplicitMove && !sourceName.empty())
            {
                if (!movePath.empty()) MarkVariableFieldMoved(sourceName, movePath);
                else if (wholeBindingSource)
                    MarkVariableMoved(sourceName, isPointeeMove(args[i]));
            }
        }
    }

bool LLVMBackend::ArgumentIsProvablyDataPointer(llvm::Value* value, const NamedVariable& arg) const
{
        if (IsNullFunctionSlotJoin(value)) return false;
        if (llvm::isa<llvm::Function>(value)) return false;               // a named function
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return false;    // parity with the direct path
        // A C NULL macro reads as a load of its backing global; the ilz macro flags make it the
        // null pointer constant nullptr is here.
        if (arg.IsCxxNullIntegerMacro && arg.IsCxxMacroGlobal)
            if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value))
                if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(load->getPointerOperand());
                    global != nullptr && cxxZeroIntegerMacroNames_.count(global->getName().str()) != 0)
                    return false;
        if (arg.TypeAndValue.IsFunctionPointer) return false;             // a closure value
        if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
            constant != nullptr && IsStringLiteralConstant(constant)) return true;
        // The only declared evidence available here: the type is a pointer. A call result with no
        // recorded shape, or a bare identifier, leaves this false.
        if (arg.TypeAndValue.Pointer) return true;
        // An explicit cast to a code type is the user's own assertion - honour it here, scoped to
        // THIS argument's own occurrence (see codeValueDataCasts_'s comment on the collision).
        if (IsDataValueCodeCast(value, arg.CastOccurrenceId)) return false;
        // A JOIN carries no declared facts at all - resolve it through the per-value DATA ledger,
        // which answers yes when an arm is proven data and none is unproven (JoinDeliversDataValue).
        return JoinDeliversDataValue(value, arg.CastOccurrenceId);
    }

bool LLVMBackend::IsLiteralZeroIntegerToPointer(llvm::Value* value, const NamedVariable& arg) const
{
        if (value == nullptr) return false;
        if (arg.IsCxxMacroGlobal)
        {
            llvm::Value* storage = value;
            if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
                storage = load->getPointerOperand();
            if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(storage);
                global != nullptr)
            {
                if (global->hasInitializer() && global->getValueType()->isIntegerTy()
                    && cxxLiteralZeroIntegerMacroNames_.count(global->getName().str()) != 0)
                    if (auto* initial = llvm::dyn_cast<llvm::ConstantInt>(global->getInitializer());
                        initial != nullptr && initial->isZero())
                        return true;
            }
            if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value);
                constant != nullptr && constant->isZero()
                    && cxxLiteralZeroIntegerMacroNames_.count(arg.CallerName) != 0)
                return true;
            // A null macro not spelled as an integer literal (NULL, also MSVC `#define NULL 0`) is a null spelling.
            if (arg.IsCxxNullIntegerMacro) return false;
        }
        if (value->getType()->isIntegerTy())
            if (auto* source = llvm::dyn_cast<llvm::ConstantInt>(value)) return source->isZero();
        if (arg.TypeAndValue.Pointer || arg.TypeAndValue.IsFunctionPointer) return false;

        const bool integerSource = arg.TypeAndValue.IsInteger() >= 0
            || arg.TypeAndValue.IsUnsignedInteger() >= 0 || arg.TypeAndValue.TypeName == "bool";
        if (!integerSource) return false;
        if (!value->getType()->isPointerTy()) return false;
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;

        llvm::Value* integer = nullptr;
        if (auto* expr = llvm::dyn_cast<llvm::ConstantExpr>(value);
            expr != nullptr && expr->getOpcode() == llvm::Instruction::IntToPtr)
            integer = expr->getOperand(0);
        else if (auto* cast = llvm::dyn_cast<llvm::CastInst>(value);
                 cast != nullptr && cast->getOpcode() == llvm::Instruction::IntToPtr)
            integer = cast->getOperand(0);

        auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(integer);
        return constant != nullptr && constant->isZero();
    }

void LLVMBackend::RejectLiteralZeroFunctionSlot(llvm::Value* value, const NamedVariable& arg,
        antlr4::ParserRuleContext* context) const
{
        const bool literalZero = IsLiteralZeroIntegerToPointer(value, arg);
        // A data-pointer null cast (ruling 2026-11-18): only the cast and `?:` joins carry the flag.
        const bool dataNull = arg.IsDataNullCast && value != nullptr && value->getType()->isPointerTy();
        if (literalZero || dataNull)
        {
            const std::string destination = arg.TypeAndValue.VariableName.empty()
                ? "a function slot" : std::format("a function slot '{}'", arg.TypeAndValue.VariableName);
            const std::string message = literalZero
                ? std::format("integer constant zero is not a null spelling for {}; use 'nullptr'", destination)
                : std::format("a data-pointer null is not a null spelling for {}; use 'nullptr'", destination);
            if (context != nullptr)
                MainListener::LogErrorContext(const_cast<LLVMBackend*>(this), context, message);
            else
                LogError(message);
        }
    }

// An integer constant zero argument (bool false is not one) - the literal-0 source of the null-spelling message.
bool LLVMBackend::IsLiteralZeroSource(const NamedVariable& arg) const
{
        NamedVariable source = arg;
        if (source.HasOriginalArgumentType)
            source.TypeAndValue = source.OriginalArgumentType;
        if (source.TypeAndValue.TypeName == "bool"
            || (source.Primary != nullptr && source.Primary->getType()->isIntegerTy(1)))
            return false;
        return IsLiteralZeroIntegerToPointer(source.Primary, source);
    }

// Does the literal 0 bind this non-function parameter on its own? One-argument scoring probe.
bool LLVMBackend::LiteralZeroAcceptedAt(const NamedVariable& zeroArg, const TypeAndValue& param)
{
        NamedVariable source = zeroArg;
        if (source.HasOriginalArgumentType)
            source.TypeAndValue = source.OriginalArgumentType;
        FunctionSymbol probe;
        probe.Parameters = { param };
        probe.IsMethod = false;
        probe.UniqueName = "__cflat_zero_probe";   // no declared C++ spelling to look up
        probe.CxxAbi.valid = false;
        probe.Recipe.paramSlots.clear();
        std::vector<NamedVariable> one{ source };
        return !ComputeOverloadFunction({ { std::move(one), probe } }).second.Parameters.empty();
    }

// True when the literal-0 function slots are the candidate's only mismatches: with a null function
// value in each such slot (positional `matched[i]` binds `sym.Parameters[i]`), the call scores viable.
bool LLVMBackend::LiteralZeroSlotIsSoleMismatch(const std::vector<NamedVariable>& matched, const FunctionSymbol& sym)
{
        std::vector<NamedVariable> probeArgs = matched;
        bool substituted = false;
        for (size_t i = 0; i < probeArgs.size() && i < sym.Parameters.size(); ++i)
        {
            const TypeAndValue& param = sym.Parameters[i];
            if (!IsFunctionValueType(param)) continue;
            // Scoring accepts a data pointer at a function<> slot; the refusal comes later, so it is a mismatch.
            if (!IsLiteralZeroSource(probeArgs[i]))
            {
                llvm::Value* value = probeArgs[i].Primary;
                if (value != nullptr && value->getType()->isPointerTy()
                    && ArgumentIsProvablyDataPointer(value, probeArgs[i]))
                    return false;
                continue;
            }
            auto* slotType = llvm::dyn_cast_or_null<llvm::PointerType>(GetType(param));
            if (slotType == nullptr) return false;
            NamedVariable nullSlot = probeArgs[i];
            nullSlot.TypeAndValue = param;
            nullSlot.TypeAndValue.VariableName.clear();
            nullSlot.HasOriginalArgumentType = false;
            nullSlot.BaseType = slotType;
            nullSlot.Primary = llvm::ConstantPointerNull::get(slotType);
            probeArgs[i] = std::move(nullSlot);
            substituted = true;
        }
        if (!substituted) return false;
        return !ComputeOverloadFunction({ { std::move(probeArgs), sym } }).second.Parameters.empty();
    }

std::string LLVMBackend::DescribeNonFunctionArgument(const NamedVariable& arg) const
{
        const auto& tn = arg.TypeAndValue.TypeName;
        if (tn.empty())
            return "a non-function pointer value";
        return std::format("a '{}{}' value", tn, arg.TypeAndValue.Pointer ? "*" : "");
    }

llvm::Value* LLVMBackend::WidenToClosureFatChecked(llvm::Value* val, const NamedVariable& arg,
        const std::string& paramName, const std::string& fieldDesc)
{
        RejectLiteralZeroFunctionSlot(val, arg);
        if (val && val->getType()->isPointerTy() && ArgumentIsProvablyDataPointer(val, arg))
        {
            // A field STORE reaches the same gate as an argument pass; name the real
            // destination so the diagnostic does not call a struct field a parameter.
            std::string action = fieldDesc.empty()
                ? std::format("pass {} to closure parameter '{}'",
                    DescribeNonFunctionArgument(arg), paramName)
                : std::format("store {} into closure field {}",
                    DescribeNonFunctionArgument(arg), fieldDesc);
            LogErrorMessage(
                "cannot {}: only a named function, a '{}' value or a lambda converts to a closure - a data pointer "
                "would be called as code. If the value really holds a code address, assert "
                "it with an explicit cast: '{}'.",
                { action, "function<>", "(function<...>)value" });
        }
        return WidenBareOrThinToClosureFat(val, arg.TypeAndValue);
    }

void LLVMBackend::CheckClosureReturnProvenance(llvm::Value* val, const NamedVariable& returnNV,
        bool thin) const
{
        RejectLiteralZeroFunctionSlot(val, returnNV);
        if (val && val->getType()->isPointerTy() && ArgumentIsProvablyDataPointer(val, returnNV))
        {
            if (thin)
                LogErrorMessage(
                    "cannot return {} as a '{}' value: only a named function, a "
                    "'{}' value or a non-capturing lambda converts to a function pointer - "
                    "a data pointer would be called as code. If the value really holds a code "
                    "address, assert it with an explicit cast: '{}'.",
                    { DescribeNonFunctionArgument(returnNV), "function<>", "function<...>",
                      "(function<...>)value" });
            else
                LogErrorMessage(
                    "cannot return {} as a closure: only a named function, a "
                    "'{}' value or a lambda converts to a closure - a data pointer "
                    "would be called as code. If the value really holds a code address, assert "
                    "it with an explicit cast: '{}'.",
                    { DescribeNonFunctionArgument(returnNV), "function<>",
                      "(function<...>)value" });
        }
    }

void LLVMBackend::CheckThinFnPtrArgProvenance(llvm::Value* val, const NamedVariable& arg,
        const std::string& paramName) const
{
        RejectLiteralZeroFunctionSlot(val, arg);
        if (val && val->getType()->isPointerTy() && ArgumentIsProvablyDataPointer(val, arg))
        {
            LogErrorMessage(
                "cannot pass {} to '{}' parameter '{}': only a named function, a "
                "'{}' value or a non-capturing lambda converts to a function pointer - "
                "a data pointer would be called as code. If the value really holds a code "
                "address, assert it with an explicit cast: '{}'.",
                { DescribeNonFunctionArgument(arg), "function<>", paramName, "function<>",
                  "(function<...>)value" });
        }
    }

void LLVMBackend::CheckThinFnPtrAssignProvenance(llvm::Value* val, const NamedVariable& arg,
        const std::string& destDesc) const
{
        RejectLiteralZeroFunctionSlot(val, arg);
        if (val && val->getType()->isPointerTy() && ArgumentIsProvablyDataPointer(val, arg))
        {
            LogErrorMessage(
                "cannot assign {} to '{}' destination {}: only a named function, a "
                "'{}' value or a non-capturing lambda converts to a function pointer - "
                "a data pointer would be called as code. If the value really holds a code "
                "address, assert it with an explicit cast: '{}'.",
                { DescribeNonFunctionArgument(arg), "function<>", destDesc, "function<>",
                  "(function<...>)value" });
        }
    }

void LLVMBackend::CheckFatClosureAssignProvenance(llvm::Value* val, const NamedVariable& arg,
        const std::string& destDesc) const
{
        RejectLiteralZeroFunctionSlot(val, arg);
        if (val && val->getType()->isPointerTy() && ArgumentIsProvablyDataPointer(val, arg))
        {
            LogErrorMessage(
                "cannot assign {} to closure destination {}: only a named function, a "
                "'{}' value or a lambda converts to a closure - a data pointer "
                "would be called as code. If the value really holds a code "
                "address, assert it with an explicit cast: '{}'.",
                { DescribeNonFunctionArgument(arg), destDesc, "function<>",
                  "(function<...>)value" });
        }
    }

llvm::Value* LLVMBackend::WidenBareOrThinToClosureFat(llvm::Value* val, const TypeAndValue& sigTV)
{
        if (auto* fn = llvm::dyn_cast<llvm::Function>(val))
            return WrapBareValueAsFatStruct(fn);
        if (val && !val->getType()->isStructTy() && val->getType()->isPointerTy())
            return WidenThinToFat(val, sigTV);   // thin function<T> -> fat Lambda<T> {code, null}
        return val;
    }

llvm::Value* LLVMBackend::LowerClosureFatToThinFnPtr(llvm::Value* val, llvm::Type* targetTy,
        const std::string& paramName, const std::vector<std::string>& captureNames)
{
        auto* envField = builder->CreateExtractValue(val, {1u}, "closure_env");
        if (llvm::isa<llvm::ConstantPointerNull>(envField))
        {
            auto* codeField = builder->CreateExtractValue(val, {0u}, "closure_code");
            return builder->CreateBitCast(codeField, targetTy, "noncap_lambda_cfn");
        }
        // A lowered-signature forwarder closure (a non-capturing literal or named body): its env
        // is the C-ABI entry itself, so that entry is the C pointer the callee needs.
        if (ClosureForwarderOf(val) != nullptr)
            return builder->CreateBitCast(envField, targetTy, "forwarder_cfn");
        if (!captureNames.empty())
        {
            // A capturing lambda literal - name what it captures so the user can see
            // exactly which variables to drop (or replace with a named function).
            // Names are already de-duplicated; show at most 5, then summarize the rest.
            const size_t count = captureNames.size();
            const size_t shown = count < 5 ? count : 5;
            std::string list;
            for (size_t k = 0; k < shown; k++)
            {
                if (k != 0) list += ", ";
                list += captureNames[k];
            }
            if (count > shown)
                LogErrorMessage(
                    "cannot pass to C function-pointer parameter '{}': this lambda captured {} {} "
                    "[{}, ... (and {} more)]. A C callback is a bare code pointer and cannot carry "
                    "captured state - pass a non-capturing lambda or a named function.",
                    { paramName, std::to_string(count), count == 1 ? "variable" : "variables", list,
                      std::to_string(count - shown) });
            else
                LogErrorMessage(
                    "cannot pass to C function-pointer parameter '{}': this lambda captured {} {} [{}]. "
                    "A C callback is a bare code pointer and cannot carry captured state - "
                    "pass a non-capturing lambda or a named function.",
                    { paramName, std::to_string(count), count == 1 ? "variable" : "variables", list });
            return nullptr;   // unreachable: LogError above does not return
        }
        // A stored function<> value - its captures are not known at the call site.
        LogErrorMessage(
            "cannot pass to C function-pointer parameter '{}': this 'function<>' value may store captured state. "
            "A C callback is a bare code pointer - pass a non-capturing lambda or a named function.",
            { paramName });
        return nullptr;   // unreachable: LogError above does not return
    }

// B2ADJ: the parameter viewed as the plain pointer it refers to (`B2* const&` -> `B2*`).
static auto CxxRefToPointerView(const auto& param)
{
        auto pointer = param;
        pointer.IsCxxRefToPointer = false;
        pointer.IsAlias = false;
        pointer.IsRvalueRef = false;
        pointer.ElemPointer = false;
        pointer.Pointer = true;
        pointer.PointerDepth = 1;
        return pointer;
}

// B2ADJ: a derived or virtual-base pointer bound to a C++ reference to a base pointer. The
// conversion is the one a by-value base pointer gets (EmitCxxArgumentBaseAdjust); null stays null.
bool LLVMBackend::CxxPointerRefNeedsBaseConversion(const NamedVariable& arg, const TypeAndValue& param) const
{
        // A `T*&&` parameter is flagged by ElemPointer, as in IsCxxNonPointerForPointerReference.
        const bool refToPointer = param.IsCxxRefToPointer || (param.IsRvalueRef && param.ElemPointer);
        if (!refToPointer || param.IsFunctionPointer || param.IsArrayView)
            return false;
        // A fixed array decays to a pointer to its element class (CxxArrayArgumentPointer).
        const TypeAndValue at = CxxArrayArgumentPointer(arg, nullptr);
        if (!at.Pointer)
            return false;
        // A pointer to a derived pointer (`DD**`, or `&p` of a `DD*`) never converts to a base
        // pointer-to-pointer: refused in the conversion below.
        if (at.ElemPointer || at.PointerDepth > 1)
            return IsCxxRecord(at.TypeName) && IsCxxRecord(param.TypeName) && at.TypeName != param.TypeName
                && IsCxxBaseOf(param.TypeName, at.TypeName);
        const TypeAndValue pointer = CxxRefToPointerView(param);
        // A private or protected base is still a conversion: it is refused in the conversion, not bound.
        uint64_t off = 0;
        bool inaccessible = false;
        const bool hiddenBase = IsCxxRecord(at.TypeName) && IsCxxRecord(param.TypeName)
            && at.TypeName != param.TypeName
            && !FindCxxBaseOffset(at.TypeName, param.TypeName, off, inaccessible) && inaccessible;
        return hiddenBase || IsCxxDerivedToBasePointer(at, pointer) || IsCxxDerivedToClangBasePointer(at, pointer);
}

llvm::Value* LLVMBackend::ConvertCxxPointerRefValue(const NamedVariable& arg, const TypeAndValue& param,
                                                    llvm::Value* value)
{
        if (value == nullptr || !CxxPointerRefNeedsBaseConversion(arg, param))
            return value;
        const TypeAndValue at = CxxArrayArgumentPointer(arg, value);
        if (at.ElemPointer || at.PointerDepth > 1)
        {
            LogError(std::format("cannot convert '{}*' to '{}*' for the argument: a pointer to a derived "
                "pointer does not convert to a pointer to its base pointer", at.TypeName, param.TypeName));
            return value;
        }
        // The same conversion and its diagnostics (a private or ambiguous base) as a by-value pointer.
        const TypeAndValue pointer = CxxRefToPointerView(param);
        return AdjustCxxPointerForStore(pointer, at, value, "the argument");
}

// True when `storage` is known to be a scalar slot smaller than `valueType`: a reference to the value
// must not bind it, the callee would read past its end.
static bool IsSlotNarrowerThanValue(const llvm::Value* storage, const llvm::Type* valueType, int depth = 0)
{
        if (storage == nullptr || valueType == nullptr || depth > 4
            || !(valueType->isIntegerTy() || valueType->isFloatingPointTy()))
            return false;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(storage))
            return llvm::any_of(phi->incoming_values(), [&](const llvm::Use& in) {
                return IsSlotNarrowerThanValue(in.get(), valueType, depth + 1); });
        const llvm::Type* slot = nullptr;
        if (const auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(storage)) slot = alloca->getAllocatedType();
        else if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(storage)) slot = gep->getResultElementType();
        else if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(storage)) slot = global->getValueType();
        return slot != nullptr && (slot->isIntegerTy() || slot->isFloatingPointTy())
            && (slot->getPrimitiveSizeInBits() + 7) / 8 < (valueType->getPrimitiveSizeInBits() + 7) / 8;
}

llvm::Value* LLVMBackend::LowerAliasByPointerArg(const NamedVariable& arg,
                                                 const TypeAndValue& param,
                                                 bool strictCxxScalarType,
                                                 bool allowPointerRefTemporary)
{
        // A `?:` over i8 / char slots is an int: the reference binds a temporary, not the narrow slot.
        if (!arg.TypeAndValue.Pointer && arg.Primary != nullptr
            && IsSlotNarrowerThanValue(arg.Storage, arg.Primary->getType()))
        {
            NamedVariable value = arg;
            value.Storage = nullptr;
            value.IsRvalue = true;
            return LowerAliasByPointerArg(value, param, strictCxxScalarType, allowPointerRefTemporary);
        }
        RejectCxxConstLvalueReferenceBinding(param, arg);
        // CVNULL r2: overload ranking refuses these first; a route that skips it stops here too.
        if (IsCxxNonPointerForPointerReference(arg, param, false))
        {
            LogErrorMessage("the parameter '{}' is a reference to a pointer and cannot bind a value "
                "that is not a pointer", { param.VariableName });
            return llvm::ConstantPointerNull::get(builder->getPtrTy());
        }
        // A bitfield has no address: a non-const lvalue reference never binds it (clang).
        if (arg.RarePtrs.get().BitfieldStorage != nullptr && param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef()
            && !param.IsConstObject())
        {
            LogErrorMessage("the parameter '{}' is a non-const reference and cannot bind a bitfield",
                            { param.VariableName });
            return nullptr;
        }
        auto* paramTy = GetType(param);
        // A named nullptr_t lvalue already has the object slot a C++ reference must borrow.
        if (param.IsCxxNullptrT && arg.TypeAndValue.IsCxxNullptrT
            && arg.Storage != nullptr)
            return arg.Storage;
        std::string sourceSpelling;
        std::string paramSpelling;
        auto cxxValueSpelling = [&](std::string typeName, std::string& spelling) {
            auto removePrefix = [&](std::string_view prefix) {
                if (!typeName.starts_with(prefix)) return;
                typeName.erase(0, prefix.size());
                while (!typeName.empty() && typeName.front() == ' ') typeName.erase(0, 1);
            };
            removePrefix("const");
            removePrefix("volatile");
            for (std::string_view suffix : { std::string_view(" const"),
                                             std::string_view(" volatile") })
                if (typeName.ends_with(suffix)) typeName.erase(typeName.size() - suffix.size());
            return CxxSpellingForCflatType(typeName, spelling);
        };
        const bool sameReferentType = !arg.TypeAndValue.Pointer && !param.Pointer
            && (strictCxxScalarType
                ? (cxxValueSpelling(arg.TypeAndValue.TypeName, sourceSpelling)
                    && cxxValueSpelling(param.TypeName, paramSpelling)
                    && SqueezeCxxSpelling(sourceSpelling) == SqueezeCxxSpelling(paramSpelling))
                : arg.BaseType == paramTy);
        if (param.IsCxxRefToPointer)
        {
            const bool nonConstPointerLvalueRef = !param.CxxConstRef() && !param.IsRvalueRef;
            if (nonConstPointerLvalueRef && IsUnwrappedFatClosure(arg) && !arg.IsRvalue
                && arg.Storage != nullptr)
            {
                if (!ClosureSlotHasOnlyTrivialCaptures(arg.Storage))
                    LogError(std::format(
                        "cannot bind a CFlat closure with captured state to non-const C++ "
                        "function-pointer reference parameter '{}'", param.VariableName));
                if (!arg.CallerName.empty())
                    if (NamedVariable* source = FindLiveNamedVariable(arg.CallerName);
                        source != nullptr && source->Storage == arg.Storage)
                        source->Primary = nullptr;
                return builder->CreateStructGEP(GetClosureFatPtrType(), arg.Storage, 0,
                                                "cxx.closure.fnptr.ref");
            }
            if (!allowPointerRefTemporary && nonConstPointerLvalueRef && arg.TypeAndValue.Pointer
                && IsCxxRvalueReferenceArgument(arg))
                LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                    "cannot bind a pointer rvalue; pass an lvalue", param.VariableName));
            if (nonConstPointerLvalueRef && param.IsFunctionPointer && !arg.IsRvalue)
            {
                llvm::Type* functionPointerType = paramTy;
                if (arg.Storage != nullptr && functionPointerType != nullptr
                    && arg.BaseType == functionPointerType)
                    return arg.Storage;
                const std::string sourceName = !arg.CallerName.empty()
                ? arg.CallerName.get() : arg.TypeAndValue.VariableName;
                if (!sourceName.empty())
                    if (NamedVariable* source = FindLiveNamedVariable(sourceName);
                        source != nullptr && source->Storage == nullptr
                        && source->Primary != nullptr
                        && (source->TypeAndValue.IsFunctionPointer
                            || llvm::isa<llvm::Function>(source->Primary->stripPointerCasts()))
                        && functionPointerType != nullptr
                        && source->Primary->getType() == functionPointerType)
                    {
                        auto* slot = AllocaAtEntry(functionPointerType, nullptr, "cxx.fnptr.ref");
                        builder->CreateStore(source->Primary, slot);
                        source->Storage = slot;
                        source->Primary = nullptr;
                        source->BaseType = functionPointerType;
                        return slot;
                    }
            }
            TypeAndValue sourcePointerType = arg.TypeAndValue;
            if (sourcePointerType.Pointer && !sourcePointerType.PointeeConst()
                && CxxArgumentPointeeConst(arg))
                sourcePointerType.SetPointeeConstBit(true);
            if (!allowPointerRefTemporary && nonConstPointerLvalueRef
                && CxxPointerReferenceNeedsConversion(arg, param))
            {
                const uint32_t sourceMask = sourcePointerType.PointeeConstMask();
                const uint32_t targetMask = param.PointeeConstMask();
                const bool addsConst = sourceMask != targetMask
                    && (sourceMask | targetMask) == targetMask;
                if (addsConst)
                    LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                        "cannot bind a pointer whose pointee const would need to be added",
                        param.VariableName));
                else if (sourceMask != targetMask)
                    LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                        "cannot bind a pointer whose pointee const would need to be removed",
                        param.VariableName));
                else if (((param.CxxVolatileMask & 1u) != 0 || param.IsCxxPointeeVolatile)
                    && !((sourcePointerType.CxxVolatileMask & 1u) != 0 || sourcePointerType.IsCxxPointeeVolatile))
                    LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                        "cannot bind a pointer whose pointee volatile would need to be added",
                        param.VariableName));
                else
                    LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                        "cannot bind a pointer conversion", param.VariableName));
            }
            // C++ T*& borrows the caller's T* slot; converted expressions need a temporary.
            // Opaque pointers make BaseType equal for a derived and a base pointer: the base test decides.
            // A fixed array decays to a pointer value: its storage is the element, not a pointer slot to borrow.
            if (arg.Storage != nullptr && arg.TypeAndValue.Pointer && arg.BaseType == paramTy
                && arg.TypeAndValue.ConstArraySize == 0 && !arg.IsRvalue
                && !CxxPointerRefNeedsBaseConversion(arg, param))
                return arg.Storage;
            // A `?:` join with a string-literal arm (also through a nested `?:`) is a pointer
            // prvalue with no slot: clang refuses it. Incoming PHIs are followed, each once.
            llvm::SmallPtrSet<llvm::PHINode*, 4> visitedJoins;
            auto reachesLiteralArm = [&](auto&& self, llvm::Value* value) -> bool {
                if (value == nullptr) return false;
                value = value->stripPointerCasts();
                if (auto* armConst = llvm::dyn_cast<llvm::Constant>(value))
                    return IsStringLiteralConstant(armConst);
                auto* join = llvm::dyn_cast<llvm::PHINode>(value);
                if (join == nullptr || !visitedJoins.insert(join).second) return false;
                for (llvm::Value* incoming : join->incoming_values())
                    if (self(self, incoming)) return true;
                return false;
            };
            // A function-pointer callee's argument has no Primary (its slot is Storage only).
            const bool literalArmJoin = llvm::isa_and_nonnull<llvm::PHINode>(arg.Primary)
                && reachesLiteralArm(reachesLiteralArm, arg.Primary);
            // A pointer join with a prvalue arm (`x + 1`, a call) is marked by the ternary builder.
            const auto* armJoin = llvm::dyn_cast_or_null<llvm::PHINode>(arg.Primary);
            const bool prvalueArmJoin = armJoin != nullptr
                && armJoin->getMetadata("cflat.ptr.prvalue.join") != nullptr;
            if ((literalArmJoin || prvalueArmJoin) && arg.Storage == nullptr && !param.CxxConstRef()
                && !param.IsRvalueRef)
            {
                LogError(std::format("the parameter '{}' is a non-const reference to a pointer and "
                    "cannot bind a pointer rvalue; pass an lvalue", param.VariableName));
                return llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(paramTy));
            }
            llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
            // A fixed array of pointers decays to the address of its first element (a pointer to pointer),
            // not to the value stored there: take the array's address as the pointer value.
            if (arg.TypeAndValue.ConstArraySize > 0 && arg.Storage != nullptr)
            {
                llvm::Type* stored = nullptr;
                if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(arg.Storage))
                    stored = alloca->getAllocatedType();
                else if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(arg.Storage))
                    stored = global->getValueType();
                if (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(stored);
                    array != nullptr && array->getElementType()->isPointerTy())
                    value = arg.Storage;
            }
            // A bare function behind a reference needs the same thin entry as the by-value slot.
            if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value); fn != nullptr && param.IsThinFnPtr())
            {
                TypeAndValue thin = param;
                thin.Pointer = thin.IsAlias = thin.IsRvalueRef = false;
                value = MakeThinFnPtrValue(fn, thin);
            }
            llvm::Value* unconverted = value;
            value = ConvertCxxPointerRefValue(arg, param, value);
            const bool converted = value != unconverted;
            value = LowerByValueArg(value, param, arg);
            if (value == nullptr)
                return llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(paramTy));
            // Every slot a reference to a pointer receives is pointer-sized (CVNULL): refuse any other.
            if (paramTy != nullptr && !paramTy->isPointerTy())
            {
                LogError(std::format("the parameter '{}' is a reference to a pointer and "
                    "cannot bind a value that is not a pointer", param.VariableName));
                return llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(paramTy));
            }
            auto* temp = AllocaAtEntry(paramTy, nullptr, "cxx.refptr.arg");
            CreateAssignment(value, temp, arg.TypeAndValue.IsUnsignedInteger() != -1);
            // A converted value spills its source: the ownership walk follows the caller's pointer.
            rrefSpillValues_[temp] = converted ? unconverted : value;
            return temp;
        }
        // The caller's own slot is the borrow. Only an exact type match may be handed over -
        // anything else (a coercion, a literal, a call result) is materialized into a temp,
        // which is a copy, exactly as binding a C++ const-reference to a converted value is.
        if (arg.Storage != nullptr && !arg.TypeAndValue.Pointer
            && !arg.TypeAndValue.IsInterface
            && IsCxxDerivedToBaseValue(arg.TypeAndValue, param, nullptr))
        {
            llvm::Value* address = arg.Storage;
            if (LowerCxxReferenceToBase(arg.TypeAndValue.TypeName, param.TypeName, arg, address))
                return address;
        }
        // A folded C++ const global still names its object: the reference binds that global's storage.
        llvm::Value* sameSlot = arg.Storage;
        if (sameSlot == nullptr && !arg.TypeAndValue.Pointer && IsCxxFoldedConstObject(arg))
            sameSlot = CxxFoldedObjectStorage(arg.RarePtrs.get().CxxFoldedConstGlobal);
        const bool cxxFunctionReferenceParam = param.IsFunctionPointer && param.Pointer
            && !param.IsCxxRefToPointer && (param.IsAlias || param.IsRvalueRef);
        const bool functionReferenceValue = IsCxxFunctionReferenceLvalue(arg)
            || arg.CxxFunctionReferenceStorageIsCode || arg.IsCxxFunctionReferenceValue
            || ((!arg.TypeAndValue.IsAlias || cxxFunctionReferenceParam)
                && IsCxxFunctionReferenceArgument(arg));
        if (!functionReferenceValue && sameSlot != nullptr && arg.BaseType == paramTy && sameReferentType
            && !arg.TypeAndValue.IsInterface)
            return sameSlot;
        if (arg.Storage == nullptr && arg.BaseType == paramTy && sameReferentType)
            if (llvm::Value* home = FindOperandHome(arg.Primary)) return home;
        llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
        value = ConvertCxxOperatorFloatOperand(value, arg, param);
        // An integer null constant of another width (`0UL` into `const int&`) is the zero of the
        // referent: the narrowing refusal is for values, and zero is the same in every width.
        if (IsNullPointerConstantArgument(arg, true) && paramTy != nullptr && paramTy->isIntegerTy())
            value = llvm::ConstantInt::get(paramTy, 0);
        else
            value = LowerByValueArg(value, param, arg);
        if (value == nullptr)
            return llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(paramTy));
        auto* temp = AllocaAtEntry(paramTy, nullptr, "aliasarg");
        CreateAssignment(value, temp, arg.TypeAndValue.IsUnsignedInteger() != -1);
        // The materialized slot holds an rvalue nothing owns; an `alias` param borrows and never
        // frees it, so without this it leaks. Registering THIS slot (not a fresh copy) keeps the
        // destruction count at one. Owned string / closure temps are registered upstream at the
        // argument-evaluation site and are not re-registered here.
        bool ternaryJoinNeedsRegistration = arg.Primary != nullptr
            && llvm::isa<llvm::PHINode>(arg.Primary)
            && !arg.TernaryTempAlreadyRegistered;
        RegisterBorrowedOwningStructTempAt(arg, temp, ternaryJoinNeedsRegistration);
        return temp;
    }

llvm::Value* LLVMBackend::LowerRvalueRefArg(const NamedVariable& arg, const TypeAndValue& param, bool cxxCallee)
{
        // nullptr_t itself is a pointer-sized value. A reference needs an address to a slot
        // containing that value; the null pointer value is never the reference address.
        const bool nullTypedArgument = IsCxxNullTypedArgument(arg);
        const bool nullIntegerArgument = IsNullPointerConstantArgument(arg, true);
        if (cxxCallee && param.IsCxxNullptrT
            && (nullTypedArgument || nullIntegerArgument))
        {
            if (nullTypedArgument && arg.Storage != nullptr
                && IsCxxRvalueReferenceArgument(arg))
                return arg.Storage;
            llvm::Type* valueType = GetType(param);
            llvm::Value* value = nullptr;
            if (nullIntegerArgument && valueType != nullptr && valueType->isPointerTy())
                value = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(valueType));
            else if (!nullIntegerArgument)
                value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
            if (valueType != nullptr && value != nullptr && value->getType() == valueType)
            {
                auto* temporary = AllocaAtEntry(valueType, nullptr, "cxx.nullptr.rrefarg");
                builder->CreateStore(value, temporary);
                return temporary;
            }
        }
        // An explicit move hands the pointer VALUE to the C++ sink and leaves the source null (the
        // move ruling): an owner, or a pointer held in a field, element or global.
        if (cxxCallee && (param.ElemPointer || param.IsCxxRefToPointer)
            && arg.TypeAndValue.Pointer && arg.IsExplicitMove)
        {
            // No storage but a value: already moved out where written; the name's slot is null by now.
            llvm::Value* slot = arg.Storage;
            if (slot == nullptr && arg.Primary == nullptr && !arg.CallerName.empty())
                slot = FindVariableStorage(arg.CallerName).Storage;
            if (slot != nullptr && slot->getType()->isPointerTy())
            {
                // A borrowed local (a lambda capture or `static` too) stays readable, bound as is; so
                // does a fixed array or view.
                if (!arg.IsOwning && (llvm::isa<llvm::AllocaInst>(slot) || FindVariableByStorage(slot) != nullptr
                        || arg.TypeAndValue.ConstArraySize != 0 || arg.TypeAndValue.IsArrayView)
                    && !CxxPointerRefNeedsBaseConversion(arg, param))
                    return slot;
                auto* ptrTy = builder->getPtrTy();
                llvm::Value* value = ConvertCxxPointerRefValue(arg, param, builder->CreateLoad(ptrTy, slot));
                auto* temp = AllocaAtEntry(ptrTy, nullptr, "cxx.moveref.arg");
                builder->CreateStore(value, temp);
                // A borrowed `T *const` object is only read: C++ moves from it by copying.
                if (arg.IsOwning || !CxxPointerObjectIsConst(arg, slot))
                    builder->CreateStore(llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy)), slot);
                return temp;
            }
        }
        // Default for T*&&: the callee reads its argument as T**, so every pointer VALUE is spilled.
        // Only a slot proven by the borrowed move above is passed as is.
        // A null pointer constant (0, 0L, nullptr), literal or `?:` pointer (depth 0) spills too.
        const bool depthZeroPointerValue = arg.TypeAndValue.ValuePointerDepth() == 0
            && (IsNullPointerConstantArgument(arg, true)
                || (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()));
        const bool pointerRvalueSink = param.IsRvalueRef && param.IsCxxRefToPointer
            && !param.IsArrayView
            && (arg.TypeAndValue.ValuePointerDepth() == 1 || depthZeroPointerValue);
        if (cxxCallee && (param.ElemPointer || pointerRvalueSink)
            && (arg.TypeAndValue.Pointer
                                  || IsNullPointerConstantArgument(arg, true)
                                  || (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy())
                                  || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary)))
        {
            TypeAndValue referent = param;
            referent.ElemPointer = false;
            referent.Pointer = true;
            referent.PointerDepth = 1;
            referent.IsAlias = false;
            referent.IsRvalueRef = false;
            if (llvm::Type* refTy = GetType(referent); refTy != nullptr && refTy->isPointerTy())
            {
                llvm::Value* value = IsNullPointerConstantArgument(arg, true)
                    ? static_cast<llvm::Value*>(llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(refTy)))
                    : (arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg));
                llvm::Value* unconverted = value;
                value = ConvertCxxPointerRefValue(arg, param, value);
                auto* temp = AllocaAtEntry(refTy, nullptr, "cxx.rrefarg");
                builder->CreateStore(value, temp);
                rrefSpillValues_[temp] = value != unconverted ? unconverted : value;
                return temp;
            }
        }
        // A pointer argument (`move p` on a T*) already IS the object's address: pass its value,
        // never the slot holding it. Pointers are opaque, so no type test can tell the two apart.
        if (arg.TypeAndValue.Pointer)
            return arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);

        if (cxxCallee && param.IsRvalueRef && !param.ElemPointer)
        {
            TypeAndValue referent = param;
            referent.Pointer = referent.IsAlias = referent.IsRvalueRef = false;
            referent.PointerDepth = 0;
            if (referent.IsPrimitive() && arg.TypeAndValue.IsPrimitive()
                && ClassifyScalarArgConversion(arg, referent) == ScalarArgConversion::Widen
                && IsProvenCxxScalarLvalue(arg))
            {
                llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                llvm::Type* valueType = GetType(referent);
                if (value != nullptr && valueType != nullptr)
                {
                    value = CreateCast(value, valueType, arg.TypeAndValue.IsUnsignedInteger() != -1,
                                       referent.IsUnsignedInteger() != -1);
                    auto* temp = AllocaAtEntry(valueType, nullptr, "cxx.rref.converted");
                    builder->CreateStore(value, temp);
                    return temp;
                }
            }
        }

        // An opaque C++ class reference is still represented by the constructor's pointer result,
        // even when its CFlat argument metadata is a by-value foreign record.
        if (cxxCallee && param.TypeName == "void")
        {
            if (arg.Storage != nullptr && arg.Storage->getType()->isPointerTy())
                return arg.Storage;
            if (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy())
                return arg.Primary;
        }

        auto aliasParam = param;
        aliasParam.Pointer = false;
        aliasParam.ElemPointer = false;
        aliasParam.IsAlias = false;

        // A loaded value from an addressable object still borrows that object's slot.
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary))
            if (load->getType() == GetType(aliasParam)
                && (arg.Storage == load->getPointerOperand() || !arg.IsRvalue
                    || arg.TypeAndValue.IsAlias))
                return load->getPointerOperand();

        return LowerAliasByPointerArg(arg, aliasParam);
    }

llvm::Value* LLVMBackend::LendSelfClosure(llvm::Value* value, const TypeAndValue& param,
                                          const NamedVariable& arg)
{
        auto* self = arg.RarePtrs.get().SelfClosureValue;
        const bool lends = self != nullptr && value == arg.Primary && !param.Pointer && !param.IsAlias
            && !param.IsMove && !param.IsUnique && !OwningSinkConsumesConcrete(param);
        if (!lends) return value;
        UnregisterOwnedClosureTemp(value);
        lentSelfCopies_.emplace_back(value);
        return self;
}

llvm::Value* LLVMBackend::LowerByValueArg(llvm::Value* value, const TypeAndValue& param, const NamedVariable& arg)
{
        value = LendSelfClosure(value, param, arg);
        if (arg.IsNullConditionalOwningValue && !param.Pointer && !param.IsAlias
            && (param.IsMove || OwningSinkConsumesConcrete(param)))
        {
            if (!IsCopyableType(arg.TypeAndValue.TypeName)
                || IsLoweredCFlatOnlyStruct(arg.TypeAndValue.TypeName))
                LogError(
                    "cannot pass an owning struct read from a null-conditional '?.' access to a "
                    "consuming parameter; use an explicit null check and move or copy the field");
            NamedVariable source;
            source.Primary = value;
            source.BaseType = value != nullptr ? value->getType() : nullptr;
            source.TypeAndValue.TypeName = arg.TypeAndValue.TypeName;
            value = CreateOverloadedFunctionCall("copy", { source });
            if (value == nullptr)
                LogError(
                    "cannot safely copy an owning struct from a null-conditional '?.' access");
        }
        // Encoded closure param (list<function<...>>::add's `T value`, a substituted generic field).
        // The encoded element has the SAME machine repr as the spelling it encodes - bare code
        // pointer (thin) or fat struct - so convert exactly as an IsFunctionPointer param would.
        if (const TypeAndValue* enc = GetEncodedClosureType(param.TypeName);
            enc && value && !param.Pointer)
        {
            if (enc->IsThinFnPtr() && value->getType()->isStructTy())
                return LowerClosureFatToThinFnPtr(value, GetType(param),
                    param.VariableName, arg.RareFields.get().LambdaCaptureNames);
            if (enc->IsThinFnPtr() && value->getType()->isPointerTy())
            {
                CheckThinFnPtrArgProvenance(value, arg, param.VariableName);
                return builder->CreateBitCast(value, GetType(param), "thinfn");
            }
            if (!enc->IsThinFnPtr() && value->getType()->isPointerTy())
                return WidenToClosureFatChecked(value, arg, param.VariableName);
        }
        // Function-pointer parameter fed the other flavour's representation, both directions.
        if (param.IsFunctionPointer && value)
        {
            // Thin `function<>` slot fed a closure fat struct (a lambda literal or a Lambda<> value).
            if (param.IsThinFnPtr() && value->getType()->isStructTy())
            {
                return LowerClosureFatToThinFnPtr(value, GetType(param),
                    param.VariableName, arg.RareFields.get().LambdaCaptureNames);
            }
            // Fat `Lambda<>` slot - shared provenance gate, identical to the direct call path.
            if (!param.IsThinFnPtr() && !value->getType()->isStructTy()
                && value->getType()->isPointerTy())
            {
                return WidenToClosureFatChecked(value, arg, param.VariableName);
            }
            // Thin `function<>` slot fed a raw pointer - same provenance gate, thin wording.
            // Check only: the lowering below (Upconvert/bitcast) is unchanged.
            if (param.IsThinFnPtr() && value->getType()->isPointerTy())
                CheckThinFnPtrArgProvenance(value, arg, param.VariableName);
        }
        if (param.TypeName == "string" && !param.Pointer
            && value && value->getType() == cflat_llvm::PointerTo(builder->getInt8Ty()))
        {
            // Implicit char* -> string coercion: string literal or char* passed to a string param.
            auto* c = llvm::dyn_cast<llvm::Constant>(value);
            if ((c && IsStringLiteralConstant(c)) || IsStringLiteralOffset(value))
                value = WrapStringLiteralAsString(value);
            else if (!VisibleOperatorCandidates("operator string", "char").empty())
            {
                NamedVariable argNV2;
                argNV2.Primary = value;
                argNV2.BaseType = value->getType();
                argNV2.TypeAndValue.TypeName = "char";
                argNV2.TypeAndValue.Pointer = true;
                value = CreateOverloadedConversionOperatorCall(
                    "operator string", { argNV2 }, "char");
            }
            else
                value = WrapStringLiteralAsString(value);
        }
        else
        {
            // Convert to match the declared parameter type (e.g. i16 -> i32; struct identity).
            // Integer -> bool converts, narrowing is refused - the paths that bind without
            // per-argument scoring (interface dispatch, a variadic candidate's declared
            // parameters) reach the check only here.
            bool argIsUnsigned = arg.TypeAndValue.IsUnsignedInteger() != -1;
            llvm::Type* destType = GetType(param);
            // The two texts feed only the narrowing error; they stay eager when spelling may change
            // state (SpellingMayHaveSideEffects).
            const bool mayNarrow = SpellingMayHaveSideEffects()
                || (value != nullptr && destType != nullptr && value->getType()->isIntegerTy()
                    && destType->isIntegerTy()
                    && value->getType()->getIntegerBitWidth() > destType->getIntegerBitWidth());
            std::string what;
            std::string spelled;
            if (mayNarrow)
            {
                what = param.VariableName.empty()
                    ? std::string("a by-value parameter")
                    : std::format("parameter '{}'", param.VariableName);
                spelled = SpellType(*this, param);
            }
            value = ConvertIntegerCallArgument(value, destType, argIsUnsigned,
                spelled, what, arg.ArithNarrowWidth,
                IntegerLiteralFitsParameter(arg, ScalarArgumentReferent(param)));
        }

        // A string not statically known to own its buffer, passed to a move parameter.
        // It may still carry the runtime OWNED bit (a plain-'string' call result, or an
        // owned local read bare) - transferring that as-is lets the callee/list adopt it.
        // A literal or view (owned bit clear) must instead be heap-copied so the callee
        // receives an independent, freeable buffer that cannot dangle or leak. The static
        // flag cannot tell these apart, so branch on the owned bit at runtime.
        if (param.IsMove && param.TypeName == "string" && !arg.IsOwningString)
        {
            auto* strTy = llvm::StructType::getTypeByName(*context, "string");
            if (strTy && GetFunction("operator new"))
            {
                auto* srcPtr = builder->CreateExtractValue(value, { 0u }, "litptr");
                auto* rawLen = builder->CreateExtractValue(value, { 1u }, "litlenraw");
                // Owned bit is _len's high bit - already-owned strings transfer without a copy.
                auto* alreadyOwned = builder->CreateICmpSLT(rawLen, builder->getInt32(0), "movearg.owned");
                // An EMPTY/default string ({ null, 0 }) has the owned bit clear but no buffer to
                // copy from: the copy path would memcpy 1 byte off a null _ptr and segfault. It
                // owns nothing, so transfer it as-is and let the callee's destructor no-op on the
                // null buffer. Reachable without any global (`string s = default; sink(move s);`)
                // and also as the re-initialized state q11 leaves in program-lifetime storage.
                auto* srcIsNull = builder->CreateICmpEQ(
                    srcPtr, llvm::ConstantPointerNull::get(cflat_llvm::PointerTo(builder->getInt8Ty())),
                    "movearg.empty");
                auto* skipCopy = builder->CreateOr(alreadyOwned, srcIsNull, "movearg.nocopy");
                auto* transferBB = builder->GetInsertBlock();
                auto* fn = transferBB->getParent();
                auto* copyBB  = llvm::BasicBlock::Create(*context, "movearg.copy",  fn);
                auto* mergeBB = llvm::BasicBlock::Create(*context, "movearg.merge", fn);
                builder->CreateCondBr(skipCopy, mergeBB, copyBB);

                // Non-owning source: heap-copy the bytes (plus the null terminator) and set
                // the OWNED bit. Mask off _len's high bit before using it as a byte count -
                // it would otherwise inflate allocSize to ~2GB and AV the memcpy.
                builder->SetInsertPoint(copyBB);
                auto* srcLen = builder->CreateAnd(rawLen, builder->getInt32(0x7FFFFFFF), "litlen");
                auto* allocSize = builder->CreateAdd(
                    builder->CreateZExt(srcLen, builder->getInt64Ty()),
                    builder->getInt64(1), "litbufsz");
                NamedVariable szArg;
                szArg.Primary  = allocSize;
                szArg.BaseType = builder->getInt64Ty();
                auto* rawPtr  = CreateOverloadedFunctionCall("operator new", { szArg });
                auto* heapPtr = builder->CreateBitCast(rawPtr, cflat_llvm::PointerTo(builder->getInt8Ty()), "litbuf");
                builder->CreateMemCpy(heapPtr, llvm::MaybeAlign(1), srcPtr, llvm::MaybeAlign(1), allocSize);
                auto* ownedLen = builder->CreateOr(srcLen, builder->getInt32(0x80000000), "ownedlen");
                llvm::Value* copyVal = llvm::UndefValue::get(strTy);
                copyVal = builder->CreateInsertValue(copyVal, heapPtr, { 0u });
                copyVal = builder->CreateInsertValue(copyVal, ownedLen, { 1u });
                auto* copyEndBB = builder->GetInsertBlock();
                builder->CreateBr(mergeBB);

                // Merge: the original owned value, or the fresh owned copy.
                builder->SetInsertPoint(mergeBB);
                auto* phi = builder->CreatePHI(strTy, 2, "movearg.val");
                phi->addIncoming(value, transferBB);
                phi->addIncoming(copyVal, copyEndBB);
                value = phi;
            }
        }

        return value;
    }

llvm::Value* LLVMBackend::LowerPointerParamArg(const NamedVariable& arg)
{
        if (!arg.TypeAndValue.Pointer && arg.Primary != nullptr
            && arg.RarePtrs.get().NullConditionalBorrowStorage == nullptr
            && IsSlotNarrowerThanValue(arg.Storage, arg.Primary->getType()))
        {
            auto* temporary = AllocaAtEntry(arg.Primary->getType(), nullptr);
            builder->CreateStore(arg.Primary, temporary);
            return temporary;
        }
        if (!arg.TypeAndValue.Pointer
            && (arg.Storage != nullptr || arg.RarePtrs.get().NullConditionalBorrowStorage != nullptr)
            && !(arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()))
        {
            // `p?.f`: borrow the field in place (null-or-field-address), never a temporary copy.
            return arg.RarePtrs.get().NullConditionalBorrowStorage != nullptr ? arg.RarePtrs.get().NullConditionalBorrowStorage : arg.Storage;
        }

        if (!arg.TypeAndValue.Pointer && arg.Storage == nullptr
            && arg.Primary != nullptr && arg.Primary->getType()->isStructTy())
        {
            auto* temporary = AllocaAtEntry(arg.Primary->getType(), nullptr);
            builder->CreateStore(arg.Primary, temporary);
            return temporary;
        }

        if (arg.Primary == nullptr && arg.Storage != nullptr
            && llvm::isa<llvm::AllocaInst>(arg.Storage))
            return LoadArgStorage(arg);

        return arg.GetValue();
    }

bool LLVMBackend::ArgumentProvablyMismatchesParameter(const NamedVariable& arg, const TypeAndValue& param) const
{
        if (!param.IsFunctionPointer && !IsEncodedClosureType(param.TypeName))
            return false;
        if (ClosureValueCanAdaptToSlot(arg, param))
            return false;
        // Second proof: two signatures that provably name different function types, at the same
        // indirection shape. Precedes the closure early-out, which such a pointer would satisfy.
        if (param.IsFunctionPointer
            && FunctionPointerShapeOf(arg.TypeAndValue, &arg) == FunctionPointerShapeOf(param, nullptr)
            && FuncPtrSignaturesProvablyDiffer(arg.TypeAndValue, param))
            return true;
        // Same proof for a NAMED function, whose signature lives in the function table rather than
        // on the argument. Shape is not consulted: a bare name is always a plain value.
        if (NamedFunctionArgMismatches(arg, param))
            return true;
        // Any recorded closure evidence disproves the mismatch.
        if (arg.TypeAndValue.IsFunctionPointer || arg.TypeAndValue.TypeName == "__closure_fat_ptr"
            || IsEncodedClosureType(arg.TypeAndValue.TypeName))
            return false;
        if (arg.Primary && llvm::isa<llvm::Function>(arg.Primary))
            return false;
        // Positive evidence only: a pointer, a struct, or an unknown shape is NOT proof.
        return arg.BaseType != nullptr
            && (arg.BaseType->isIntegerTy() || arg.BaseType->isFloatingPointTy());
    }

bool LLVMBackend::PointerArgIntoByValueParam(const NamedVariable& arg, const TypeAndValue& param) const
{
        return arg.TypeAndValue.Pointer && !param.Pointer && !param.IsInterface
            && !param.IsFunctionPointer && !param.TypeName.empty()
            && arg.TypeAndValue.TypeName == param.TypeName
            && IsDataStructure(param.TypeName)
            && !IsRawPointerToCoreUnique(arg, param);
    }

bool LLVMBackend::PointerArgIntoByValuePrimitiveParam(const NamedVariable& arg, const TypeAndValue& param) const
{
        // A bare `nullptr` carries no type flag at all, so it is proven from the CONSTANT instead.
        // Both proofs are confined to a by-value primitive slot, where no pointer is ever legal.
        bool argIsPointer = (arg.TypeAndValue.Pointer && arg.BaseType && arg.BaseType->isPointerTy())
            || (arg.Primary && llvm::isa<llvm::ConstantPointerNull>(arg.Primary));
        return argIsPointer
            && !param.Pointer && !param.IsInterface && !param.IsFunctionPointer
            && !param.IsArrayView && param.ConstArraySize == 0
            && param.IsPrimitive() && param.TypeName != "void";
    }

bool LLVMBackend::IsAddressedUniqueSlotToRawSlot(const NamedVariable& arg,
        const TypeAndValue& source, const TypeAndValue& param) const
{
        return arg.RarePtrs.get().AddressedUniqueSlot != nullptr
            && source.IsProvenSinglePointerDepth()
            && IsCoreUniqueType(source.TypeName)
            && param.IsProvenDoublePointer()
            && !param.IsInterface && !param.IsFunctionPointer
            && MangledGenericArgument(*this, source.TypeName) == param.TypeName
            && !IsInterfaceType(param.TypeName);
}

/*
 * A slot address `&p` / `&pp` bound to a C++ reference to a pointer (referent depth r): the slot
 * must hold the referent's class, and its pointee const levels follow C++ reference binding. A
 * non-const lvalue or `&&` reference needs an exact match (binding the slot directly); a `const&`
 * also binds a temporary when the qualification conversion is legal (const added at a level
 * needs const at every level above it, so `T**` never becomes `const T**`).
 */
bool LLVMBackend::CxxRefSlotBinds(const TypeAndValue& slot, const TypeAndValue::FuncPtrParam& p,
                                  std::string* error) const
{
    const int referentDepth = p.CxxReferentDepth;
    if (referentDepth < 1 || slot.ProvenPointerDepth() != referentDepth + 1 || p.ConstMask < 0)
        return false;
    if (slot.TypeName.empty() || slot.TypeName != p.TypeName)
    {
        if (error != nullptr)
        {
            TypeAndValue referent;
            referent.TypeName = p.TypeName;
            referent.Pointer = true;
            referent.PointerDepth = referentDepth;
            referent.ElemPointer = referentDepth >= 2;
            TypeAndValue shownSlot = slot;
            if (shownSlot.TypeName.empty()) shownSlot.TypeName = p.TypeName;
            *error = std::format("is a reference to '{}' and the argument '{}' addresses a slot of "
                "another type", SpellType(*this, referent), SpellType(*this, shownSlot));
        }
        return false;
    }
    const uint32_t valueMask = TypeAndValue::ConstBitsBelow(referentDepth);
    const uint32_t sourceMask = slot.PointeeConstMask() & valueMask;
    const uint32_t targetMask = static_cast<uint32_t>(p.ConstMask) & valueMask;
    // The slot itself const (`N* const* pp` given as `&pp` for `N*&`) never binds a non-const ref.
    const bool slotConst = (slot.PointeeConstMask() & TypeAndValue::ConstBitAt(referentDepth)) != 0;
    const bool constReference = (static_cast<uint32_t>(p.ConstMask)
        & TypeAndValue::ConstBitAt(p.PointerDepth)) != 0;
    const bool nonConstLvalue = p.IsCxxLvalueRef && !p.IsRvalueRef && !constReference;
    if (sourceMask == targetMask && !(slotConst && nonConstLvalue)) return true;
    // Only a const& binds the converted temporary; a `&&` would bind the caller slot itself.
    bool qualificationOk = constReference && (sourceMask & ~targetMask) == 0;
    for (int level = 0; qualificationOk && level < referentDepth; ++level)
    {
        if ((sourceMask & TypeAndValue::ConstBitAt(level)) == (targetMask & TypeAndValue::ConstBitAt(level)))
            continue;
        for (int above = level + 1; above < referentDepth; ++above)
            if ((targetMask & TypeAndValue::ConstBitAt(above)) == 0) qualificationOk = false;
    }
    if (qualificationOk) return true;
    if (error != nullptr)
    {
        if (slotConst && nonConstLvalue && sourceMask == targetMask)
            *error = "cannot bind a pointer whose pointee const would need to be removed";
        else
            *error = (sourceMask | targetMask) == targetMask
                ? "cannot bind a pointer whose pointee const would need to be added"
                : "cannot bind a pointer whose pointee const would need to be removed";
    }
    return false;
}

std::string LLVMBackend::FuncPtrArgDepthMismatch(const NamedVariable& arg,
        const TypeAndValue::FuncPtrParam& p) const
{
        if (!p.Pointer || p.PointerDepth < 1 || p.TypeName == "void" || p.TypeName.empty())
            return "";

        /*
         * A C++ reference-to-pointer slot given a pointer PRVALUE (`&object`, `&p`, nullptr): a
         * non-const lvalue `T*&` / `T**&` never binds one, and a referent deeper than the value is
         * a depth mismatch. `T* const&` / `T*&&` bind a temporary (the call lowering makes it);
         * a value one level deeper than the referent is the CFlat spelling of the slot itself.
         */
        bool slotSpelling = false;
        if (p.CxxReferentDepth >= 1)
        {
            const bool nullArgument = IsNullPointerConstantArgument(arg, true)
                || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary);
            int prvalueDepth = 0;
            if (arg.IsAddressOfPlainObject && arg.TypeAndValue.Pointer && arg.TypeAndValue.PointerDepth == 0
                && !arg.TypeAndValue.ElemPointer)
                prvalueDepth = 1;
            else if (arg.IsCxxAddressOfPointerValue && arg.TypeAndValue.IsProvenDoublePointer())
                prvalueDepth = 2;
            TypeAndValue referent;
            referent.TypeName = p.TypeName;
            referent.Pointer = true;
            referent.PointerDepth = p.CxxReferentDepth;
            referent.ElemPointer = p.CxxReferentDepth >= 2;
            const std::string referentShown = SpellType(*this, referent);
            const bool constReference = p.ConstMask >= 0 && (static_cast<uint32_t>(p.ConstMask)
                & TypeAndValue::ConstBitAt(p.PointerDepth)) != 0;
            const bool nonConstLvalue = p.IsCxxLvalueRef && !p.IsRvalueRef && !constReference;
            if (nullArgument && nonConstLvalue)
                return std::format("is a non-const reference to '{}' and cannot bind 'nullptr'; pass a "
                    "pointer variable's address", referentShown);
            if (prvalueDepth > 0 && prvalueDepth < p.CxxReferentDepth)
            {
                TypeAndValue shownArgument = arg.TypeAndValue;
                if (shownArgument.TypeName.empty()) shownArgument.TypeName = p.TypeName;
                return std::format("is a reference to '{}' and the argument has type '{}' - the pointer "
                    "depths differ", referentShown, SpellType(*this, shownArgument));
            }
            if (prvalueDepth == p.CxxReferentDepth && nonConstLvalue)
                return std::format("is a non-const reference to '{}' and cannot bind the pointer rvalue "
                    "'{}'; pass a pointer variable's address", referentShown,
                    prvalueDepth == 1 ? "&object" : "&pointer");
            // A `const&` / `&&` slot binds the prvalue's temporary: no depth judgement below applies.
            if (!nonConstLvalue && (nullArgument || prvalueDepth == p.CxxReferentDepth)) return "";
            // One level deeper than the referent is the CFlat slot spelling (`&p` for `N*&`, `&pp`
            // for `N**&`); CxxRefSlotBinds judges it once the plain depth check refuses.
            slotSpelling = !nullArgument && arg.TypeAndValue.DepthIsAboutThisValue()
                && arg.TypeAndValue.ProvenPointerDepth() == p.CxxReferentDepth + 1
                && (arg.TypeAndValue.PointerDepth > 0 || arg.TypeAndValue.ElemPointer);
        }
        // Rebuild the parameter as a judgeable value: depth 2 is what ElemPointer would say.
        TypeAndValue param;
        param.TypeName = p.TypeName;
        param.Pointer = true;
        param.PointerDepth = p.PointerDepth;
        param.ElemPointer = p.PointerDepth >= 2;
        param.IsCxxRefToPointer = p.IsCxxRefToPointer;
        if (p.IsCxxRefToPointer && p.PointerDepth >= 1 && p.ConstMask >= 0
            && !arg.TypeAndValue.PointerDepthRefuses(param)
            && arg.TypeAndValue.TypeName == p.TypeName)
        {
            const int valueDepth = p.PointerDepth;
            const uint32_t valueMask = TypeAndValue::ConstBitsBelow(valueDepth);
            const uint32_t sourceMask = arg.TypeAndValue.PointeeConstMask() & valueMask;
            const uint32_t targetMask = static_cast<uint32_t>(p.ConstMask) & valueMask;
            const bool constReference = (static_cast<uint32_t>(p.ConstMask)
                & TypeAndValue::ConstBitAt(p.PointerDepth)) != 0;
            if (sourceMask != targetMask)
            {
                const bool addsOnly = (sourceMask | targetMask) == targetMask;
                if (!(constReference && addsOnly))
                {
                    if (addsOnly)
                        return "cannot bind a pointer whose pointee const would need to be added";
                    return "cannot bind a pointer whose pointee const would need to be removed";
                }
            }
        }
        else if (p.IsAlias && p.PointerDepth >= 2 && p.ConstMask >= 0
            && !arg.TypeAndValue.PointerDepthRefuses(param)
            && arg.TypeAndValue.TypeName == p.TypeName)
        {
            const int valueDepth = p.PointerDepth - 1;
            const uint32_t valueMask = TypeAndValue::ConstBitsBelow(valueDepth);
            const uint32_t sourceMask = arg.TypeAndValue.PointeeConstMask() & valueMask;
            const uint32_t targetMask = static_cast<uint32_t>(p.ConstMask) & valueMask;
            const bool constReference = (static_cast<uint32_t>(p.ConstMask)
                & TypeAndValue::ConstBitAt(p.PointerDepth)) != 0;
            if (!constReference && sourceMask != targetMask)
            {
                if ((sourceMask | targetMask) == targetMask)
                    return "cannot bind a pointer whose pointee const would need to be added";
                return "cannot bind a pointer whose pointee const would need to be removed";
            }
        }
        // A reference-to-pointer slot keeps the referent-depth judgement above; only a plain pointer
        // parameter takes the `&object` depth-1 proof.
        const bool depthRefused = p.IsCxxRefToPointer || p.IsAlias
            ? arg.TypeAndValue.PointerDepthRefuses(param) : arg.ArgumentPointerDepthRefuses(param);
        if (IsAddressedUniqueSlotToRawSlot(arg, arg.TypeAndValue, param) || !depthRefused)
            return "";
        if (slotSpelling)
        {
            std::string slotError;
            if (CxxRefSlotBinds(arg.TypeAndValue, p, &slotError)) return "";
            if (!slotError.empty()) return slotError;
        }

        TypeAndValue parameterBase;
        parameterBase.TypeName = p.TypeName;
        std::string shown = SpellType(*this, parameterBase);
        // A primitive pointer argument carries no CFlat TypeName; report only the depth then.
        const int argumentDepth = arg.TypeAndValue.EffectiveProvenPointerDepth();
        const bool legacyTooDeep = argumentDepth == 2 && p.PointerDepth == 1;
        const bool legacyTooShallow = argumentDepth == 1 && p.PointerDepth == 2;
        TypeAndValue shownArgument = arg.TypeAndValue;
        if (shownArgument.TypeName.empty() && !legacyTooDeep && !legacyTooShallow)
            shownArgument.TypeName = param.TypeName;
        std::string argShown = SpellType(*this, shownArgument);
        if (!legacyTooDeep && !legacyTooShallow)
        {
            const TypeAndValue& parameter = param;
            std::string parameterShown = SpellType(*this, parameter);
            return std::format("has type '{}' and the argument has type '{}' - the pointer depths differ",
                parameterShown.empty() ? std::format("pointer depth {}", p.PointerDepth) : parameterShown,
                argShown.empty() ? std::format("pointer depth {}", argumentDepth) : argShown);
        }
        if (legacyTooShallow)
            return std::format("has type '{}**' and the argument has {} - there is no "
                "implicit address-of. Take its address with '&' at the call site", shown,
                argShown.empty() ? std::string("one fewer level of indirection")
                                 : std::format("type '{}'", argShown));
        return std::format("has type '{}*' and the argument has {} - there is no implicit "
            "dereference. Dereference it with '*' at the call site", shown,
            argShown.empty() ? std::string("one more level of indirection")
                             : std::format("type '{}'", argShown));
    }

bool LLVMBackend::DiagnoseProvableInterfaceArgMismatch(const std::string& ifaceName,
        const std::string& methodName, const std::vector<NamedVariable>& args,
        const std::vector<TypeAndValue>& params, bool reportPointee)
{
        const std::string displayIface = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
        FunctionSymbol slotShape;
        slotShape.Parameters = params;
        for (size_t i = 0; i < args.size() && i < params.size(); i++)
        {
            if (IsAddressedUniqueSlotToRawSlot(args[i], args[i].TypeAndValue, params[i]))
                continue;
            // The call rule's pointee arm (UnrelatedPointeePair): the overload failure keeps its
            // name, the cast hint rides on it (the direct-call wording).
            if (TypeAndValue from, to;
                reportPointee && UnrelatedPointeePair(args[i], slotShape, i, from, to))
            {
                LogError(std::format("no overload of '{}' matches the given arguments.\n  {}",
                                     methodName, ImplicitIntegerPointeeConversionText(from, to)));
                return true;
            }
            if (ArgumentProvablyMismatchesParameter(args[i], params[i]))
            {
                std::string why = DescribeFuncPtrSignatureMismatch(args[i].TypeAndValue, params[i]);
                LogErrorMessage("no method of '{}.{}' matches the given arguments{}",
                    { displayIface, methodName, why.empty() ? "" : " - " + why });
                return true;
            }
            if (args[i].TypeAndValue.PointerDepthRefuses(params[i]))
            {
                const int argumentDepth = args[i].TypeAndValue.EffectiveProvenPointerDepth();
                const int parameterDepth = params[i].ProvenPointerDepth();
                const bool tooDeep = argumentDepth > parameterDepth;
                const bool legacyDepthMismatch =
                    (tooDeep && argumentDepth == 2 && parameterDepth == 1)
                    || (!tooDeep && argumentDepth == 1 && parameterDepth == 2);
                std::string shown = SpellType(*this, params[i]);
                TypeAndValue shownArgument = args[i].TypeAndValue;
                if (shownArgument.TypeName.empty() && !legacyDepthMismatch)
                    shownArgument.TypeName = params[i].TypeName;
                std::string argShown = SpellType(*this, shownArgument);
                if (!legacyDepthMismatch)
                {
                    LogErrorMessage(
                        "call to '{}.{}': parameter {} '{}' has type '{}' and the argument has type '{}' - "
                        "the pointer depths differ.",
                        { displayIface, methodName, std::to_string(i), params[i].VariableName,
                          shown.empty() ? std::format("pointer depth {}", parameterDepth) : shown,
                          argShown.empty() ? std::format("pointer depth {}", argumentDepth) : argShown });
                }
                else if (tooDeep)
                {
                    LogErrorMessage(
                        "call to '{}.{}': parameter {} '{}' has type '{}' and the argument has {} - "
                        "there is no implicit dereference. Dereference it with '{}' at the call site.",
                        { displayIface, methodName, std::to_string(i), params[i].VariableName,
                          shown, argShown.empty() ? std::string("one more level of indirection")
                                           : std::format("type '{}'", argShown), "*" });
                }
                else
                {
                    LogErrorMessage(
                        "call to '{}.{}': parameter {} '{}' has type '{}' and the argument has {} - "
                        "there is no implicit address-of. Take its address with '{}' at the call site.",
                        { displayIface, methodName, std::to_string(i), params[i].VariableName,
                          shown, argShown.empty() ? std::string("one fewer level of indirection")
                                           : std::format("type '{}'", argShown), "&" });
                }
                return true;
            }
            if (PointerArgIntoByValueParam(args[i], params[i]))
            {
                // Rendered when the rendering is provably writable source; a nested instantiation
                // stays raw and loses the advice clause rather than naming a type that cannot exist.
                std::string shown = SpellType(*this, params[i]);
                if (!shown.empty())
                {
                    LogErrorMessage(
                        "call to '{}.{}': cannot pass a '{}' to by-value parameter '{}' of type '{}' - "
                        "there is no implicit dereference. Write '{}' at the call site to pass the "
                        "pointee, or declare the parameter as '{}'.",
                        { displayIface, methodName, std::format("{}*", shown), params[i].VariableName,
                          shown, "*", std::format("{}*", shown) });
                }
                else
                {
                    LogErrorMessage(
                        "call to '{}.{}': cannot pass a '{}' to by-value parameter '{}' of type '{}' - "
                        "there is no implicit dereference. Write '{}' at the call site to pass the "
                        "pointee.",
                        { displayIface, methodName, std::format("{}*", shown), params[i].VariableName,
                          shown, "*" });
                }
                return true;
            }
            if (PointerArgIntoByValuePrimitiveParam(args[i], params[i]))
            {
                LogErrorMessage(
                    "call to '{}.{}': cannot pass a pointer to by-value parameter '{}' of type '{}' - "
                    "an address is not of type '{}'. Dereference it with '{}' at the call site, or "
                    "declare the parameter as '{}'.",
                    { displayIface, methodName, params[i].VariableName, SpellType(*this, params[i]),
                      std::format("{}*", SpellType(*this, params[i])), "*",
                      std::format("{}*", SpellType(*this, params[i])) });
                return true;
            }
        }
        return false;
    }

int LLVMBackend::ResolveInterfaceMethodSlot(const std::string& ifaceName, const std::string& methodName,
        const std::vector<InterfaceMethod>& methods, const std::vector<NamedVariable>& args,
        std::vector<NamedVariable>& matchedArgs, int& fallbackDefaultSlot, bool constReceiver,
        const std::vector<antlr4::ParserRuleContext*>* argumentContexts)
{
        matchedArgs = args;
        fallbackDefaultSlot = -1;
        const std::string displayIface = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
        auto sameParameterShape = [](const TypeAndValue& left, const TypeAndValue& right) {
            return left.TypeName == right.TypeName && left.Pointer == right.Pointer
                && left.ElemPointer == right.ElemPointer && left.PointerDepth == right.PointerDepth
                && left.ConstMask == right.ConstMask && left.IsAlias == right.IsAlias
                && left.IsRvalueRef == right.IsRvalueRef && left.IsMove == right.IsMove
                && left.IsArrayView == right.IsArrayView && left.IsInterface == right.IsInterface
                && left.IsFunctionPointer == right.IsFunctionPointer;
        };
        auto sameMethodSignature = [&](const InterfaceMethod& left, const InterfaceMethod& right) {
            if (left.Parameters.size() != right.Parameters.size()) return false;
            for (size_t i = 0; i < left.Parameters.size(); ++i)
                if (!sameParameterShape(left.Parameters[i], right.Parameters[i])) return false;
            return true;
        };

        NamedVariable receiverArg;
        receiverArg.TypeAndValue.TypeName = ifaceName;
        receiverArg.TypeAndValue.Pointer = true;
        receiverArg.TypeAndValue.IsInterface = true;
        receiverArg.TypeAndValue.IsInterfacePointer = true;
        receiverArg.TypeAndValue.VariableName = "this";
        receiverArg.IsThisReceiver = true;
        TypeAndValue receiverParam = receiverArg.TypeAndValue;

        size_t inheritedCount = 0;
        if (auto parents = interfaceParents.find(ResolveInterfaceName(ifaceName));
            parents != interfaceParents.end())
            for (const auto& parentName : parents->second)
                if (const auto* parentMethods = FindInterface(parentName))
                    inheritedCount += parentMethods->size();

        std::vector<int> allByName;
        std::vector<int> ownByName;
        for (int i = 0; i < static_cast<int>(methods.size()); ++i)
            if (methods[i].Name == methodName)
            {
                allByName.push_back(i);
                if (static_cast<size_t>(i) >= inheritedCount)
                    ownByName.push_back(i);
            }
        std::vector<int> byName;
        for (int inheritedIdx : allByName)
        {
            const bool redeclared = static_cast<size_t>(inheritedIdx) < inheritedCount
                && std::any_of(ownByName.begin(), ownByName.end(), [&](int ownIdx) {
                    return sameMethodSignature(methods[inheritedIdx], methods[ownIdx]);
                });
            if (!redeclared) byName.push_back(inheritedIdx);
        }
        const bool hasConstOverload = constReceiver
            && std::any_of(byName.begin(), byName.end(), [&](int idx) {
                return methods[idx].IsConst;
            });
        if (hasConstOverload)
        {
            receiverArg.TypeAndValue.ConstMask = 1u;
            std::erase_if(byName, [&](int idx) { return !methods[idx].IsConst; });
        }
        if (byName.empty())
        {
            LogErrorMessage("interface '{}' has no method '{}'", { displayIface, methodName });
            return -1;
        }

        auto helperSet = [&](const InterfaceMethod& method) -> const std::vector<FunctionSymbol>* {
            if (method.DefaultWrapperName.empty()) return nullptr;
            auto it = functionTable.find(method.DefaultWrapperName);
            return it == functionTable.end() ? nullptr : &it->second;
        };
        auto helperMatchesMethod = [&](const FunctionSymbol& helper, const InterfaceMethod& method) {
            if (helper.IsMethod || helper.Parameters.empty()
                || helper.Parameters.size() > method.Parameters.size() + 1)
                return false;
            for (size_t i = 1; i < helper.Parameters.size(); ++i)
                if (!sameParameterShape(helper.Parameters[i], method.Parameters[i - 1]))
                    return false;
            return true;
        };

        std::vector<size_t> availableArities;
        std::vector<int> exactSlots;
        std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> candidates;
        for (int idx : byName)
        {
            const InterfaceMethod& method = methods[idx];
            availableArities.push_back(method.Parameters.size());
            if (method.Parameters.size() == args.size())
            {
                exactSlots.push_back(idx);
                std::vector<NamedVariable> candidateArgs{ receiverArg };
                candidateArgs.insert(candidateArgs.end(), args.begin(), args.end());
                std::vector<TypeAndValue> methodParams{ receiverParam };
                methodParams.insert(methodParams.end(), method.Parameters.begin(), method.Parameters.end());
                std::vector<NamedVariable> matched = MatchFunction(candidateArgs, methodParams, false, true);
                if (matched.empty()) continue;

                FunctionSymbol sym;
                sym.UniqueName = std::to_string(idx);
                sym.SourceName = displayIface + "." + methodName;
                sym.ReturnType = method.ReturnType;
                sym.Parameters = std::move(methodParams);
                sym.IsMethod = true;
                candidates.emplace_back(std::move(matched), std::move(sym));
                continue;
            }

            const auto* helpers = helperSet(method);
            if (helpers == nullptr || args.size() >= method.Parameters.size()) continue;
            for (const FunctionSymbol& helper : *helpers)
            {
                if (!helperMatchesMethod(helper, method)) continue;
                const size_t helperArity = helper.Parameters.size() - 1;
                availableArities.push_back(helperArity);
                if (helperArity != args.size()) continue;
                if (fallbackDefaultSlot < 0) fallbackDefaultSlot = idx;

                std::vector<TypeAndValue> helperParams(helper.Parameters.begin() + 1,
                                                       helper.Parameters.end());
                std::vector<NamedVariable> candidateArgs{ receiverArg };
                candidateArgs.insert(candidateArgs.end(), args.begin(), args.end());
                std::vector<TypeAndValue> candidateParams{ receiverParam };
                candidateParams.insert(candidateParams.end(), helperParams.begin(), helperParams.end());
                std::vector<NamedVariable> matched = MatchFunction(candidateArgs, candidateParams, false, true);
                if (matched.empty()) continue;

                FunctionSymbol sym;
                sym.UniqueName = std::to_string(idx);
                sym.SourceName = displayIface + "." + methodName;
                sym.ReturnType = method.ReturnType;
                sym.Parameters = std::move(candidateParams);
                sym.IsMethod = true;
                candidates.emplace_back(std::move(matched), std::move(sym));
            }
        }

        if (candidates.empty())
        {
            if (fallbackDefaultSlot >= 0)
                return -1;
            if (!exactSlots.empty())
            {
                const int idx = exactSlots.front();
                if (!args.empty())
                {
                    auto matched = MatchFunction(args, methods[idx].Parameters);
                    if (!matched.empty()) matchedArgs = matched;
                }
                // The pointee hint names one slot only when it is the lone arity match.
                if (DiagnoseProvableInterfaceArgMismatch(ifaceName, methodName, matchedArgs,
                                                          methods[idx].Parameters,
                                                          exactSlots.size() == 1))
                    return -1;
                LogError(std::format("no overload of '{}' matches the given arguments.", methodName));
                return -1;
            }

            std::sort(availableArities.begin(), availableArities.end());
            availableArities.erase(std::unique(availableArities.begin(), availableArities.end()),
                                   availableArities.end());
            std::string expected;
            for (size_t i = 0; i < availableArities.size(); ++i)
            {
                if (i > 0) expected += (i + 1 == availableArities.size()) ? " or " : ", ";
                expected += std::to_string(availableArities[i]);
            }
            LogErrorMessage(
                "no overload of interface method '{}.{}' takes {} argument(s); expected {}",
                { displayIface, methodName, std::to_string(args.size()), expected });
            return -1;
        }

        std::vector<FunctionSymbol> tiedCandidates;
        const auto& [scored, winner] = ComputeOverloadFunction(candidates, &tiedCandidates);
        std::vector<int> ambiguousSlots;
        for (const auto& tied : tiedCandidates)
        {
            const int idx = std::stoi(tied.UniqueName);
            if (std::find(ambiguousSlots.begin(), ambiguousSlots.end(), idx) == ambiguousSlots.end())
                ambiguousSlots.push_back(idx);
        }
        const int winnerIdx = winner.UniqueName.empty() ? -1 : std::stoi(winner.UniqueName);
        for (size_t i = 0; winnerIdx >= 0 && i < candidates.size(); ++i)
            for (size_t j = i + 1; j < candidates.size(); ++j)
            {
                const int leftIdx = std::stoi(candidates[i].second.UniqueName);
                const int rightIdx = std::stoi(candidates[j].second.UniqueName);
                if (winnerIdx != leftIdx && winnerIdx != rightIdx) continue;
                if (methods[leftIdx].Parameters.size() == args.size()
                    && methods[rightIdx].Parameters.size() == args.size())
                    continue;
                bool sameCallTypes = true;
                for (size_t argIdx = 0; argIdx < args.size(); ++argIdx)
                    if (!sameParameterShape(methods[leftIdx].Parameters[argIdx],
                                            methods[rightIdx].Parameters[argIdx]))
                    {
                        sameCallTypes = false;
                        break;
                    }
                if (!sameCallTypes) continue;
                for (int idx : { leftIdx, rightIdx })
                    if (std::find(ambiguousSlots.begin(), ambiguousSlots.end(), idx)
                        == ambiguousSlots.end())
                        ambiguousSlots.push_back(idx);
            }

        if (!ambiguousSlots.empty())
        {
            std::string candidateList;
            for (int idx : ambiguousSlots)
            {
                std::string params;
                for (const auto& param : methods[idx].Parameters)
                    params += (params.empty() ? "" : ", ") + SpellType(*this, param);
                candidateList += (candidateList.empty() ? "" : ", ")
                    + displayIface + "." + methodName + "(" + params + ")";
            }
            LogErrorMessage(
                "ambiguous call to '{}.{}': no candidate ranks better than the others: {}. "
                "Cast the argument to the parameter type you mean.",
                { displayIface, methodName, candidateList });
            return -1;
        }

        if (winner.UniqueName.empty())
        {
            if (fallbackDefaultSlot >= 0)
                return -1;
            if (!exactSlots.empty())
            {
                const int firstSlot = candidates.empty()
                    ? exactSlots.front() : std::stoi(candidates.front().second.UniqueName);
                const auto& firstMethod = methods[firstSlot];
                std::vector<NamedVariable> diagnosticArgs = args;
                if (!candidates.empty() && !candidates.front().first.empty())
                {
                    diagnosticArgs = candidates.front().first;
                    diagnosticArgs.erase(diagnosticArgs.begin());
                }
                if (!candidates.empty())
                {
                    // A literal 0 at a function<> slot gets the null-spelling message only when it is
                    // the sole mismatch of a candidate and no other candidate takes that 0 at a non-function slot.
                    for (size_t ci = 0; ci < candidates.size(); ++ci)
                    {
                        const auto& [matched, sym] = candidates[ci];
                        if (!LiteralZeroSlotIsSoleMismatch(matched, sym)) continue;
                        bool otherAcceptsZero = false;
                        for (size_t cj = 0; cj < candidates.size() && !otherAcceptsZero; ++cj)
                        {
                            if (cj == ci) continue;
                            const auto& [otherMatched, otherSym] = candidates[cj];
                            for (size_t p = 0; p < otherMatched.size() && p < otherSym.Parameters.size(); ++p)
                                if (!IsFunctionValueType(otherSym.Parameters[p])
                                    && IsLiteralZeroSource(otherMatched[p])
                                    && LiteralZeroAcceptedAt(otherMatched[p], otherSym.Parameters[p]))
                                {
                                    otherAcceptsZero = true;
                                    break;
                                }
                        }
                        if (otherAcceptsZero) continue;
                        for (size_t p = 0; p < matched.size() && p < sym.Parameters.size(); ++p)
                        {
                            if (!IsFunctionValueType(sym.Parameters[p]) || !IsLiteralZeroSource(matched[p]))
                                continue;
                            // matched[0] is the receiver; argumentContexts covers the explicit arguments.
                            antlr4::ParserRuleContext* context = nullptr;
                            if (argumentContexts != nullptr && p >= 1 && p - 1 < argumentContexts->size())
                                context = (*argumentContexts)[p - 1];
                            NamedVariable originalArg = matched[p];
                            if (originalArg.HasOriginalArgumentType)
                                originalArg.TypeAndValue = originalArg.OriginalArgumentType;
                            RejectLiteralZeroFunctionSlot(originalArg.Primary, originalArg, context);
                            return -1;
                        }
                    }
                    if (DiagnoseProvableInterfaceArgMismatch(ifaceName, methodName, diagnosticArgs,
                                                              firstMethod.Parameters,
                                                              exactSlots.size() == 1))
                        return -1;
                    for (size_t i = 0; i < diagnosticArgs.size()
                         && i < firstMethod.Parameters.size(); ++i)
                    {
                        if (RejectFuncPtrShapeMismatch(diagnosticArgs[i], firstMethod.Parameters[i])
                            || RejectCodeValueIntoDataParam(diagnosticArgs[i], firstMethod.Parameters[i],
                                                           ifaceName, methodName))
                            return -1;
                        const auto& arg = diagnosticArgs[i];
                        const auto& param = firstMethod.Parameters[i];
                        auto* paramType = GetType(param);
                        if (ClassifyScalarArgConversion(arg, param) == ScalarArgConversion::Narrow
                            && arg.BaseType != nullptr && arg.BaseType->isIntegerTy()
                            && paramType != nullptr && paramType->isIntegerTy())
                        {
                            const std::string parameter = param.VariableName.empty()
                                ? std::format("parameter {}", i)
                                : std::format("parameter '{}'", param.VariableName);
                            const std::string target = SpellType(*this, param);
                            const std::string what = parameter + " of '" + displayIface + "."
                                + methodName + "'";
                            LogErrorMessage(
                                "cannot pass a {}-bit integer to {}: implicit integer narrowing "
                                "to '{}' is not allowed at a call argument - cast it explicitly "
                                "with '({})'",
                                { std::to_string(arg.BaseType->getIntegerBitWidth()), what,
                                  target, target });
                        }
                    }
                }
                auto isObjectPointer = [&](const TypeAndValue& type) {
                    return type.Pointer && !type.IsInterface && !type.IsFunctionPointer
                        && !type.IsArrayView && type.ValuePointerDepth() == 1
                        && !type.ElemPointer && !type.TypeName.empty()
                        && IsDataStructure(type.TypeName);
                };
                const bool unrankedObjectPointers = !args.empty()
                    && std::all_of(args.begin(), args.end(), [&](const NamedVariable& arg) {
                        return isObjectPointer(arg.TypeAndValue);
                    })
                    && std::all_of(byName.begin(), byName.end(), [&](int idx) {
                        const auto& params = methods[idx].Parameters;
                        return params.size() == args.size()
                            && std::all_of(params.begin(), params.end(), [&](const TypeAndValue& param) {
                                return isObjectPointer(param);
                            });
                    });
                if (unrankedObjectPointers)
                {
                    int pointerSlot = -1;
                    size_t bestDerivedCount = SIZE_MAX;
                    bool tiedPointerSlots = false;
                    for (int idx : exactSlots)
                    {
                        const auto& params = methods[idx].Parameters;
                        bool related = params.size() == args.size();
                        size_t derivedCount = 0;
                        for (size_t i = 0; related && i < args.size(); ++i)
                        {
                            const TypeAndValue& actual = args[i].TypeAndValue;
                            const TypeAndValue& param = params[i];
                            if (actual.ValuePointerDepth() != param.ValuePointerDepth()
                                || (actual.ConstMask & ~param.ConstMask) != 0)
                            {
                                related = false;
                                break;
                            }
                            const bool exactPointee = ResolveTypeAlias(actual.TypeName)
                                == ResolveTypeAlias(param.TypeName);
                            const bool derivedPointee = !exactPointee
                                && IsCxxRecord(actual.TypeName) && IsCxxRecord(param.TypeName)
                                && IsCxxBaseOf(param.TypeName, actual.TypeName);
                            if (derivedPointee) ++derivedCount;
                            else if (!exactPointee) related = false;
                        }
                        if (!related) continue;
                        if (derivedCount < bestDerivedCount)
                        {
                            pointerSlot = idx;
                            bestDerivedCount = derivedCount;
                            tiedPointerSlots = false;
                        }
                        else if (derivedCount == bestDerivedCount)
                            tiedPointerSlots = true;
                    }
                    if (tiedPointerSlots)
                    {
                        LogError(std::format("ambiguous call to '{}.{}' with object pointer arguments",
                                             displayIface, methodName));
                        return -1;
                    }
                    if (pointerSlot >= 0)
                    {
                        auto matched = MatchFunction(args, methods[pointerSlot].Parameters);
                        if (!matched.empty()) matchedArgs = std::move(matched);
                        return pointerSlot;
                    }
                }
                // Keep exact calls and safely lowerable scalar widenings.
                bool safelyLowerableScalars = diagnosticArgs.size() == firstMethod.Parameters.size();
                for (size_t i = 0; safelyLowerableScalars && i < diagnosticArgs.size(); ++i)
                {
                    const auto conversion = ClassifyScalarArgConversion(
                        diagnosticArgs[i], firstMethod.Parameters[i]);
                    safelyLowerableScalars = conversion == ScalarArgConversion::Exact
                        || conversion == ScalarArgConversion::Widen;
                    auto* targetType = GetType(firstMethod.Parameters[i]);
                    // A native call never converts an integer to floating point (direct call refuses it).
                    if (safelyLowerableScalars && diagnosticArgs[i].BaseType != nullptr
                        && diagnosticArgs[i].BaseType->isIntegerTy()
                        && targetType != nullptr && targetType->isFloatingPointTy())
                        safelyLowerableScalars = false;
                    if (safelyLowerableScalars && diagnosticArgs[i].BaseType != nullptr
                        && diagnosticArgs[i].BaseType->isFloatingPointTy())
                    {
                        if (targetType != nullptr && targetType->isFloatingPointTy()
                            && diagnosticArgs[i].BaseType->getPrimitiveSizeInBits().getFixedValue()
                                > targetType->getPrimitiveSizeInBits().getFixedValue())
                            safelyLowerableScalars = false;
                    }
                }
                if (safelyLowerableScalars)
                {
                    matchedArgs = std::move(diagnosticArgs);
                    return firstSlot;
                }
            }
            LogError(std::format("no overload of '{}' matches the given arguments.", methodName));
            return -1;
        }

        int selectedIdx = std::stoi(winner.UniqueName);
        if (!scored.empty())
        {
            matchedArgs = scored;
            matchedArgs.erase(matchedArgs.begin());
        }
        else if (!candidates.front().first.empty())
        {
            matchedArgs = candidates.front().first;
            matchedArgs.erase(matchedArgs.begin());
        }

        const InterfaceMethod& selected = methods[selectedIdx];
        std::vector<NamedVariable> diagnosticArgs = args;
        for (const auto& candidate : candidates)
            if (candidate.second.UniqueName == std::to_string(selectedIdx))
            {
                diagnosticArgs = candidate.first;
                if (!diagnosticArgs.empty()) diagnosticArgs.erase(diagnosticArgs.begin());
                break;
            }
        if (args.size() == selected.Parameters.size()
            && DiagnoseProvableInterfaceArgMismatch(ifaceName, methodName, diagnosticArgs,
                                                     selected.Parameters))
            return -1;
        return selectedIdx;
    }

llvm::Value* LLVMBackend::CallInterfaceMethod(llvm::Value* ifacePtr, const std::string& ifaceName,
        const std::string& methodName, const std::vector<NamedVariable>& extraArgNVs,
        const NullIfaceDispatchSite* site, const NamedVariable* userReceiver,
        const std::vector<antlr4::ParserRuleContext*>* argumentContexts, const void* braceCallSite)
{
        auto fatTy = GetFatPtrType();
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());

        auto vtablePtrField = builder->CreateStructGEP(fatTy, ifacePtr, 0);
        auto vtablePtr = builder->CreateLoad(ptrTy, vtablePtrField);

        // Record only - the definitely-null proof needs the finished block (see
        // RunNullIfaceDispatchCheck). The vtable load is the anchor: it is used by the call
        // below, so it cannot be erased out from under the deferred walk.
        if (site != nullptr)
            RecordPendingNullIfaceDispatch(*site, ifacePtr, vtablePtr, ifaceName);

        auto dataPtrField = builder->CreateStructGEP(fatTy, ifacePtr, 1);
        auto dataPtr = builder->CreateLoad(ptrTy, dataPtrField);

        const auto* ifaceMethods = FindInterface(ifaceName);
        if (ifaceMethods == nullptr)
        {
            LogErrorMessage("unknown interface '{}'",
                { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }) });
            return nullptr;
        }

        const std::string displayMethod = SpellType(*this, TypeAndValue{ .TypeName = ifaceName })
            + "." + methodName;
        auto callDefaultWrapper = [&](const InterfaceMethod& wrapperMethod) {
            NamedVariable ifaceArg = userReceiver != nullptr ? *userReceiver : NamedVariable{};
            ifaceArg.TypeAndValue.TypeName = ifaceName;
            ifaceArg.TypeAndValue.Pointer = false;
            ifaceArg.TypeAndValue.ElemPointer = false;
            ifaceArg.TypeAndValue.IsInterface = true;
            ifaceArg.TypeAndValue.IsInterfacePointer = false;
            ifaceArg.TypeAndValue.VariableName.clear();
            ifaceArg.IsThisReceiver = true;
            ifaceArg.Primary = builder->CreateLoad(fatTy, ifacePtr, "iface_default_receiver");
            ifaceArg.BaseType = fatTy;
            ifaceArg.Storage = ifacePtr;

            std::vector<NamedVariable> helperArgs;
            helperArgs.reserve(extraArgNVs.size() + 1);
            helperArgs.push_back(std::move(ifaceArg));
            helperArgs.insert(helperArgs.end(), extraArgNVs.begin(), extraArgNVs.end());
            return CreateOverloadedFunctionCall(wrapperMethod.DefaultWrapperName, helperArgs,
                                                false, displayMethod);
        };
        const bool constReceiver = userReceiver != nullptr
            && (userReceiver->TypeAndValue.ConstMask & 1u) != 0;
        if (constReceiver)
        {
            std::string constObject, constReason;
            if (ConstReceiverReason(*userReceiver, constObject, constReason))
            {
                bool hasConstBindable = false;
                std::vector<int> bindableNonConstSlots;
                for (int i = 0; i < static_cast<int>(ifaceMethods->size()); ++i)
                {
                    const auto& method = (*ifaceMethods)[i];
                    if (method.Name != methodName) continue;
                    if (method.Parameters.size() != extraArgNVs.size()) continue;
                    auto bound = MatchFunction(extraArgNVs, method.Parameters, false, true);
                    bool methodBinds = bound.size() == extraArgNVs.size();
                    for (size_t argIndex = 0; methodBinds && argIndex < extraArgNVs.size(); ++argIndex)
                    {
                        auto* targetType = GetType(method.Parameters[argIndex]);
                        const auto conversion = ClassifyScalarArgConversion(
                            extraArgNVs[argIndex], method.Parameters[argIndex]);
                        if (conversion == ScalarArgConversion::Widen
                            && extraArgNVs[argIndex].BaseType != nullptr
                            && extraArgNVs[argIndex].BaseType->isIntegerTy()
                            && targetType != nullptr && targetType->isFloatingPointTy())
                            methodBinds = false;
                    }
                    if (!methodBinds) continue;
                    if (method.IsConst) hasConstBindable = true;
                    else bindableNonConstSlots.push_back(i);
                }
                if (!hasConstBindable && bindableNonConstSlots.size() == 1)
                {
                    const auto& method = (*ifaceMethods)[bindableNonConstSlots.front()];
                    RefuseConstInterfaceReceiverCall(*userReceiver, ifaceName, methodName, &method);
                    return nullptr;
                }
            }
        }
        std::vector<NamedVariable> callArgNVs;
        int fallbackDefaultSlot = -1;
        int methodIdx = ResolveInterfaceMethodSlot(ifaceName, methodName, *ifaceMethods,
                                                   extraArgNVs, callArgNVs, fallbackDefaultSlot,
                                                   constReceiver, argumentContexts);
        if (methodIdx < 0)
        {
            if (fallbackDefaultSlot >= 0)
                return callDefaultWrapper((*ifaceMethods)[fallbackDefaultSlot]);
            return nullptr;
        }
        const InterfaceMethod* methodInfo = &(*ifaceMethods)[methodIdx];
        if (extraArgNVs.size() < methodInfo->Parameters.size())
            return callDefaultWrapper(*methodInfo);
        if (userReceiver != nullptr && !methodInfo->IsConst)
            RefuseConstInterfaceReceiverCall(*userReceiver, ifaceName, methodName);

        bool receiverResolved = false;
        if (userReceiver != nullptr && userReceiver->Storage != nullptr)
        {
            auto* block = builder->GetInsertBlock();
            auto it = builder->GetInsertPoint();
            while (it != block->begin())
            {
                --it;
                auto* store = llvm::dyn_cast<llvm::StoreInst>(&*it);
                if (store == nullptr || store->getPointerOperand() != userReceiver->Storage)
                    continue;
                if (const auto* box = FindInterfaceBoxByFatValue(store->getValueOperand());
                    box != nullptr && box->InterfaceName == ifaceName)
                {
                    NoteThisClosureMemberCall(LookupInterfaceMethodImpl(box->SourceClassName,
                                                                        *methodInfo));
                    receiverResolved = true;
                }
                break;
            }
        }
        // For a parameter or an indirect interface value, reject if a registered implementation
        // of this slot contains the deferred copy. Unknown implementor sets remain inconclusive.
        if (userReceiver != nullptr && !receiverResolved)
        {
            std::vector<std::string> implementors;
            if (EnumerateInterfaceImplementors(ifaceName, implementors, true))
                for (const auto& structName : implementors)
                {
                    const auto* callee = LookupInterfaceMethodImpl(structName, *methodInfo);
                    const size_t siteCount = thisClosureCopySites_.size();
                    NoteThisClosureMemberCall(callee);
                    if (thisClosureCopySites_.size() != siteCount) break;
                }
        }

        // A C++ class `T*` parameter refuses a C++ const result (or a local that inherited its
        // const), as the direct method call does.
        for (size_t i = 0; i < methodInfo->Parameters.size() && i < callArgNVs.size(); i++)
        {
            const TypeAndValue& param = methodInfo->Parameters[i];
            if (!param.Pointer || param.IsAlias || param.IsRvalueRef || !IsCxxRecord(param.TypeName))
                continue;
            const NamedVariable& arg = callArgNVs[i];
            const TypeAndValue& source = arg.HasOriginalArgumentType
                ? arg.OriginalArgumentType.get() : arg.TypeAndValue;
            std::string from, to;
            if (ConversionDiscardsConst(ArgumentPointerValue(arg), source, param, from, to, false, true))
                LogError(std::format(
                    "cannot pass argument {} ('{}') to parameter '{}' ('{}'): the conversion "
                    "discards const", i + 1, from, param.VariableName, to));
        }

        std::vector<TypeAndValue> transferParams = methodInfo->Parameters;
        for (auto& param : transferParams)
        {
            if (!InterfaceParamConsumesOwnership(param)) continue;
            param.IsOwningSink = true;
            param.IsInterfaceSink = true;
        }

        for (size_t i = 0; i < methodInfo->Parameters.size() && i < callArgNVs.size(); i++)
        {
            if (!callArgNVs[i].IsBonded) continue;
            if (!methodInfo->Parameters[i].IsMove
                && !InterfaceCallMayRetainBondedArg(ifaceName, methodName,
                                                     methodInfo->Parameters.size(), (unsigned)i))
                continue;
            LogErrorMessage(
                "cannot pass bonded value to interface method '{}.{}' parameter '{}' - bonded values cannot be transferred out of their source's scope",
                { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), methodName,
                  methodInfo->Parameters[i].VariableName });
        }

        // Method indices start at 1 (slot 0 is type ID)
        auto fnPtrField = builder->CreateGEP(ptrTy, vtablePtr, builder->getInt32(methodIdx + 1));
        auto fnPtr = builder->CreateLoad(ptrTy, fnPtrField);

        // Record the return type so the call site can populate the result's TypeAndValue
        // (needed for chaining a method on the result, e.g. `e.toJson().data()`).
        lastCallReturnType = methodInfo->ReturnType;

        lastCxxRetTemp_ = nullptr;
        lastCxxRetValue_ = nullptr;
        lastLoweredRetTemp_ = nullptr;
        lastLoweredRetValue_ = nullptr;
        const bool cxxSretReturn = !methodInfo->ReturnType.Pointer
            && !methodInfo->ReturnType.IsAlias
            && !methodInfo->ReturnType.IsArrayView
            && ReturnsViaSretAbi(methodInfo->ReturnType.TypeName);
        std::vector<TypeAndValue> interfaceRecipeParams;
        TypeAndValue receiver;
        receiver.TypeName = ifaceName;
        receiver.Pointer = true;
        interfaceRecipeParams.push_back(receiver);
        interfaceRecipeParams.insert(interfaceRecipeParams.end(), methodInfo->Parameters.begin(),
                                     methodInfo->Parameters.end());
        AbiRecipe cxxSretRecipe = ComputeCxxReturnAbiRecipe(methodInfo->ReturnType,
                                                            interfaceRecipeParams);
        llvm::Value* cxxSretDest = nullptr;
        bool cxxSretDestFromDeclaration = false;
        if (cxxSretReturn)
        {
            auto* structTy = GetType(methodInfo->ReturnType);
            if (structTy == nullptr || !structTy->isStructTy())
                return nullptr;
            if (pendingCxxSretDest_ != nullptr
                && pendingCxxSretTypeName_ == methodInfo->ReturnType.TypeName)
            {
                cxxSretDest = pendingCxxSretDest_;
                cxxSretDestFromDeclaration = true;
                pendingCxxSretDest_ = nullptr;
                pendingCxxSretTypeName_.clear();
            }
            else
            {
                const uint64_t align = module->getDataLayout().getABITypeAlign(structTy).value();
                cxxSretDest = AllocaAtEntry(structTy, nullptr, "cxx.interface.rettemp", align);
                // A lowered CFlat-only result keeps CFlat by-value ownership: not ledger-owned.
                if (IsCFlatSretValue(methodInfo->ReturnType.TypeName))
                {
                    lastLoweredRetTemp_ = cxxSretDest;
                    // A native in-place result is adopted by its declaration like a ctor result.
                    if (ReturnsViaNativeSret(methodInfo->ReturnType.TypeName))
                        lastLoweredInPlaceRetTemp_ = cxxSretDest;
                }
                else
                {
                    RegisterOwnedStructTemp(cxxSretDest, methodInfo->ReturnType.TypeName);
                    lastCxxRetTemp_ = cxxSretDest;
                }
            }
        }

        llvm::Type* retTy = cxxSretReturn ? builder->getVoidTy()
                                          : GetFunctionReturnABIType(methodInfo->ReturnType);
        std::vector<llvm::Type*> paramTypes;
        if (cxxSretReturn)
            paramTypes.push_back(cflat_llvm::PointerTo(GetType(methodInfo->ReturnType)));
        paramTypes.push_back(ptrTy);
        for (size_t i = 0; i < methodInfo->Parameters.size(); ++i)
        {
            const auto& p = methodInfo->Parameters[i];
            const size_t recipeIndex = i + 1;
            const bool byVal = recipeIndex < cxxSretRecipe.paramSlots.size()
                && cxxSretRecipe.paramSlots[recipeIndex].kind == AbiSlot::ByVal;
            // Match the definition's ByVal recipe and alias-borrow lowering.
            paramTypes.push_back(byVal || ParameterUsesInPlaceStorage(p)
                ? cflat_llvm::PointerTo(GetType(p))
                : (ParameterIsAliasByPointer(p) ? cflat_llvm::PointerTo(GetType(p))
                                                : GetType(p)));
            if (ParameterCarriesRawArrayCount(p))
                paramTypes.push_back(builder->getInt64Ty());
        }
        if (ReturnCarriesRawArrayCount(methodInfo->ReturnType))
            paramTypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
        auto fnTy = llvm::FunctionType::get(retTy, paramTypes, false);

        // callArgNVs is arity-matched to Parameters by the resolver, so no clamp here: a
        // mismatched arity was already rejected instead of silently truncating the call.
        std::vector<llvm::Value*> callArgs;
        std::vector<size_t> paramCallArgIndexes;
        if (cxxSretReturn)
            callArgs.push_back(cxxSretDest);
        callArgs.push_back(dataPtr);
        for (size_t i = 0; i < callArgNVs.size() && i < methodInfo->Parameters.size(); i++)
        {
            auto& nv = callArgNVs[i];
            const auto& param = methodInfo->Parameters[i];
            ConvertTupleArgument(nv, param);
            if (!nv.TypeAndValue.Pointer && (param.Pointer || param.IsAlias)
                && IsCxxRecord(param.TypeName)
                && HasImplicitClassConversionOperator(nv.TypeAndValue.TypeName,
                                                       /*includePointerTargets*/ true))
            {
                bool ambiguous = false;
                std::vector<std::string> ambiguousCandidates;
                CxxConversionOperatorTo(nv.TypeAndValue.TypeName, param, false, nullptr,
                    &ambiguous, &ambiguousCandidates, &nv, nullptr,
                    /*allowTemplateRequest*/ false);
                if (ambiguous)
                    ReportAmbiguousCxxConversion(nv.TypeAndValue.TypeName, param,
                                                 ambiguousCandidates);
            }
            // A C++ class into a scalar (or unscoped enum) parameter converts through its conversion operator, as a direct call does.
            if (!nv.TypeAndValue.Pointer && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && (IsPrimitiveTypeName(ResolveTypeAlias(param.TypeName)) || !ResolveEnumTypeName(param.TypeName).empty())
                && IsCxxRecord(nv.TypeAndValue.TypeName))
            {
                TypeAndValue convertTo;
                CxxClassScalarSlotDest(param, convertTo);
                bool ambiguous = false;
                std::vector<std::string> ambiguousCandidates;
                const std::string conversion = convertTo.TypeName.empty() ? std::string()
                    : CxxConversionOperatorTo(nv.TypeAndValue.TypeName, convertTo, false, nullptr,
                        &ambiguous, &ambiguousCandidates, &nv);
                if (ambiguous)
                    ReportAmbiguousCxxConversion(nv.TypeAndValue.TypeName, convertTo, ambiguousCandidates);
                if (conversion.empty() || !ApplyCxxConversionOperator(nv, convertTo, false))
                    LogError(std::format("cannot pass C++ class '{}' to interface method '{}.{}': it does not convert to parameter {}",
                        DisplayCxxClassName(nv.TypeAndValue.TypeName), ifaceName, methodName, i + 1));
            }
            const std::string argumentType = SpellType(*this, nv.TypeAndValue);
            const bool referenceConversionOperator = (param.IsAlias || param.IsRvalueRef)
                && !param.IsCxxRefToPointer && !param.ElemPointer && IsCxxRecord(param.TypeName)
                && !nv.TypeAndValue.Pointer
                && !CxxConversionOperatorTo(nv.TypeAndValue.TypeName, param, false,
                    nullptr, nullptr, nullptr, &nv).empty();
            if (referenceConversionOperator)
            {
                if (!ApplyCxxConversionOperator(nv, param, false))
                {
                    LogError(std::format(
                        "cannot bind C++ reference argument '{}' to interface method '{}.{}'",
                        argumentType, ifaceName, methodName));
                    return nullptr;
                }
            }
            else
            {
                const bool pointerConversionOperator = param.Pointer
                    && !param.IsAlias && !param.IsCxxRefToPointer && !param.IsFunctionPointer
                    && !nv.TypeAndValue.Pointer
                    && !CxxConversionOperatorTo(nv.TypeAndValue.TypeName, param, false,
                        nullptr, nullptr, nullptr, &nv).empty();
                if (pointerConversionOperator
                    && !ApplyCxxConversionOperator(nv, param, false))
                {
                    LogError(std::format(
                        "cannot materialize implicit C++ pointer conversion for argument '{}' "
                        "to interface method '{}.{}'",
                        argumentType, ifaceName, methodName));
                    return nullptr;
                }
            }
            // A proven C++ record pointer builds a by-value C++ class parameter through its ctor.
            if (nv.AllowCxxClassPointerCtorConversion && nv.TypeAndValue.Pointer && !param.Pointer
                && !param.IsAlias && IsCxxRecord(param.TypeName)
                && !MaterializeImplicitCxxClassArgument(nv, param, nullptr))
            {
                LogError(std::format(
                    "cannot materialize implicit C++ class argument '{}' for interface method '{}.{}'",
                    argumentType, ifaceName, methodName));
                return nullptr;
            }
            const size_t firstCallArg = callArgs.size();
            const size_t recipeIndex = i + 1; // slot zero is the interface receiver
            const bool byValSlot = recipeIndex < cxxSretRecipe.paramSlots.size()
                && cxxSretRecipe.paramSlots[recipeIndex].kind == AbiSlot::ByVal;
            const bool inPlaceParam = ParameterUsesInPlaceStorage(param);
            // A derived value whose base subobject is ambiguous has no slice (clang refuses it).
            if (!nv.TypeAndValue.Pointer && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && IsCxxAmbiguousBase(nv.TypeAndValue.TypeName, param.TypeName)
                && !CflatClassParamCopyInitsByCtorTemplate(nv, param)
                && !SelectsCxxNonCopyCtorForDerived(param.TypeName, nv, nv.TypeAndValue, false)
                && RejectCxxAmbiguousBaseConversion(nv.TypeAndValue.TypeName, param.TypeName))
                return nullptr;
            // A different C++ class value copy-initializes a by-value C++ class parameter through
            // its converting ctor (template or listed), as `T v = arg;` and a direct call do.
            if (!nv.TypeAndValue.Pointer && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && IsCxxRecord(param.TypeName) && IsCxxRecord(nv.TypeAndValue.TypeName)
                && ResolveTypeAlias(nv.TypeAndValue.TypeName) != ResolveTypeAlias(param.TypeName)
                && (IsCxxBaseOf(param.TypeName, nv.TypeAndValue.TypeName)
                        // A derived value slices unless a base ctor (template or `B(const D&)`) wins.
                        ? (CflatClassParamCopyInitsByCtorTemplate(nv, param)
                           || SelectsCxxNonCopyCtorForDerived(param.TypeName, nv, nv.TypeAndValue,
                                                              false))
                        : (CanImplicitlyConstructCxxClass(nv, param)
                           || CflatClassParamCopyInitsByCtorTemplate(nv, param))))
            {
                // A ByVal slot is the parameter object itself: construct there, no extra copy.
                llvm::Value* slot = byValSlot
                    ? AllocaAtEntry(cxxSretRecipe.paramSlots[recipeIndex].structTy, nullptr,
                                    "cxx.interface.argconv",
                                    cxxSretRecipe.paramSlots[recipeIndex].align)
                    : nullptr;
                std::string refusal;
                if (ConvertThroughCxxConvertingCtor(nv, param.TypeName, slot, refusal)
                    != CxxConvertingCtorResult::Converted)
                {
                    LogError(std::format(
                        "cannot materialize implicit C++ class argument '{}' for interface method '{}.{}'",
                        argumentType, ifaceName, methodName));
                    return nullptr;
                }
                if (slot != nullptr)
                {
                    if (IsForeignNontrivialCxxClass(param.TypeName)
                        && !IsCxxParamDestroyedInCallee(param.TypeName))
                        RegisterOwnedStructTemp(slot, param.TypeName);
                    callArgs.push_back(slot);
                    paramCallArgIndexes.push_back(firstCallArg);
                    continue;
                }
            }

            if (inPlaceParam)
            {
                llvm::Value* sourceSlot = nv.Storage;
                if (sourceSlot == nullptr)
                    if (auto* load = llvm::dyn_cast<llvm::LoadInst>(nv.Primary))
                        sourceSlot = load->getPointerOperand();
                const bool prvalueArgument = nv.IsRvalue || nv.IsCFlatBraceInitTemp
                    || nv.TernaryTempAlreadyRegistered
                    || (nv.Primary != nullptr && IsProducedTempValue(nv.Primary));
                if (prvalueArgument && sourceSlot != nullptr && sourceSlot->getType()->isPointerTy())
                {
                    const bool alreadyTracked = std::any_of(pendingOwnedStructTemps.begin(),
                        pendingOwnedStructTemps.end(), [&](const PendingOwnedStructTemp& temp) {
                            return temp.Alloca == sourceSlot;
                        });
                    if (auto* ctorLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(nv.Primary))
                        MarkNativeCtorResultPassedInPlace(ctorLoad);
                    // An interface sink: the implementation destroys the slot, so the caller must not.
                    if (transferParams[i].IsInterfaceSink) ReleaseOwnedStructTempInPlace(sourceSlot);
                    else if (!alreadyTracked) RegisterOwnedArgumentTemp(sourceSlot, param.TypeName, nv.Primary);
                    callArgs.push_back(sourceSlot);
                }
                else
                {
                    llvm::Value* value = nv.Primary != nullptr ? nv.Primary : LoadArgStorage(nv);
                    auto* slot = AllocaAtEntry(GetType(param), nullptr, "inplace.interface.arg");
                    RaiseAllocaAlignment(slot, GetEffectiveAlignmentForType(param.TypeName,
                                                                            GetType(param)));
                    builder->CreateStore(value, slot);
                    if (!transferParams[i].IsInterfaceSink) RegisterBorrowedByValueArgTemp(nv, param);
                    callArgs.push_back(slot);
                }
                if (ParameterCarriesRawArrayCount(param))
                    callArgs.push_back(RawArrayCountArgument(nv));
                paramCallArgIndexes.push_back(firstCallArg);
                continue;
            }

            if (byValSlot)
            {
                // A CFlat holder prvalue (struct with a C++ field) from a call: its lowered sret
                // source is the one owned temp, moved into the by-value slot as a native call does.
                if (nv.Storage == nullptr && nv.IsRvalue && !nv.TypeAndValue.Pointer
                    && !IsForeignNontrivialCxxClass(param.TypeName)
                    && HasForeignNontrivialCxxField(param.TypeName))
                    if (auto* produced = llvm::dyn_cast_or_null<llvm::LoadInst>(nv.Primary))
                        nv.Storage = produced->getPointerOperand();
                if (nv.Storage == nullptr)
                {
                    LogError(std::format(
                        "cannot pass C++ class '{}' through interface method '{}.{}': the argument must "
                        "have addressable storage so its copy or move constructor can run",
                        DisplayCxxClassName(param.TypeName), ifaceName, methodName));
                    continue;
                }
                const bool forwardedDefaultParam = nv.IsDefaultParamForward
                    && nv.Storage->getType()->isPointerTy()
                    && !nv.TypeAndValue.Pointer && !nv.TypeAndValue.IsAlias
                    && !nv.TypeAndValue.IsRvalueRef
                    && ResolveTypeAlias(nv.TypeAndValue.TypeName)
                        == ResolveTypeAlias(param.TypeName);
                const bool cxxObject = IsForeignNontrivialCxxClass(param.TypeName);
                const bool holderParam = !cxxObject && HasForeignNontrivialCxxField(param.TypeName);
                const bool ownedCxxPrvalue = (cxxObject || holderParam) && !param.IsMove
                    && !nv.IsExplicitMove
                    && IsOwnedCxxPrvalueArgument(
                        nv, cxxSretRecipe.paramSlots[recipeIndex].structTy);
                if ((cxxObject && (ownedCxxPrvalue || forwardedDefaultParam))
                    || (holderParam && ownedCxxPrvalue))
                {
                    if (IsCxxParamDestroyedInCallee(param.TypeName) || holderParam)
                    {
                        if (auto* storageJoin = llvm::dyn_cast_or_null<llvm::PHINode>(nv.Storage))
                            for (unsigned arm = 0; arm < storageJoin->getNumIncomingValues(); ++arm)
                                UnregisterOwnedStructTemp(storageJoin->getIncomingValue(arm));
                        else
                            UnregisterOwnedStructTemp(nv.Storage);
                    }
                    callArgs.push_back(nv.Storage);
                    if (ParameterCarriesRawArrayCount(param))
                        callArgs.push_back(RawArrayCountArgument(nv));
                    paramCallArgIndexes.push_back(firstCallArg);
                    continue;
                }
                auto* temp = AllocaAtEntry(cxxSretRecipe.paramSlots[recipeIndex].structTy,
                                           nullptr, "cxx.interface.argtemp",
                                           cxxSretRecipe.paramSlots[recipeIndex].align);
                const bool cflatHolder = !cxxObject
                    && HasForeignNontrivialCxxField(param.TypeName);
                const bool interfaceHolderCopy = transferParams[i].IsInterfaceSink
                    && param.IsMove && cflatHolder && IsCopyableType(param.TypeName);
                const bool useMove = (param.IsMove && !interfaceHolderCopy) || nv.IsExplicitMove
                    || nv.CxxParamLastUse || nv.IsRvalue;
                if (!EmitCxxByValueParamConstruct(param.TypeName, temp, nv.Storage, useMove,
                                                  "into an interface by-value parameter",
                                                  CxxConstReceiverKind(nv) != 0))
                    continue;
                if (cxxObject && !IsCxxParamDestroyedInCallee(param.TypeName))
                    RegisterOwnedStructTemp(temp, param.TypeName);
                if (nv.CxxParamLastUse && !cflatHolder
                    && !nv.IsElementAccess && nv.FieldName.empty())
                {
                    const std::string sourceName = nv.CallerName.empty()
                ? nv.TypeAndValue.VariableName : nv.CallerName.get();
                    MarkVariableMoved(sourceName);
                }
                callArgs.push_back(temp);
                if (ParameterCarriesRawArrayCount(param))
                    callArgs.push_back(RawArrayCountArgument(nv));
                paramCallArgIndexes.push_back(firstCallArg);
                continue;
            }

            // Same closure SHAPE gate the direct call path applies (RejectFuncPtrShapeMismatch):
            // a vtable slot lowers each argument by bit pattern, so a mismatch is called as code.
            if (!param.IsInterface && RejectFuncPtrShapeMismatch(nv, param))
                return nullptr;

            // Code value into a DATA parameter: the scorer's gate, which this path never runs.
            if (RejectCodeValueIntoDataParam(nv, param, ifaceName, methodName))
                return nullptr;

            // Array-view parameter gate, shared with the direct-call door: a vtable slot lowers
            // by the same ABI, so a forged view is called as one and cannot be lowered here.
            if (param.IsArrayView
                && RejectArrayViewParamBinding(nv, param, DeferredText([&] { return ifaceName + "." + methodName; })))
                return nullptr;
            // The direct-call count check, applied to the union of the implementors' requirements.
            if (param.IsArrayView && InterfaceImplRequiresArrayViewCount(ifaceName, *methodInfo, i))
                RequireKnownArrayViewCount(nv,
                    param.VariableName.empty() ? std::to_string(i + 1) : param.VariableName,
                    DeferredText([&] { return ifaceName + "." + methodName; }), nullptr);

            if (IsImplicitPrimitiveToPointer(param, nv, nv.Primary))
            {
                LogError(DescribeImplicitPrimitiveToPointer(
                    param, nv, nv.Primary, "pass",
                    std::format("parameter '{}' of interface method '{}.{}'",
                                param.VariableName, ifaceName, methodName)));
                return nullptr;
            }

            // A blessed unique<IFace> wrapper is not an implementor: borrow the fat value it holds
            // through get(), the same lowering the direct call path applies.
            if (!param.IsArrayView && IsCoreUniqueToImplementor(nv, param))
            {
                llvm::Value* boxed = BoxCoreUniqueImplementor(nv, param);
                if (boxed == nullptr) return nullptr;
                callArgs.push_back(boxed);
            }
            else if (IsNullptrForInterface(nv, param))
            {
                callArgs.push_back(NullInterfaceValue());
            }
            else if (IsCoreUniqueToInterfaceBorrow(nv, param))
            {
                llvm::Value* boxed = BorrowCoreUniqueAsInterface(nv, param);
                if (boxed == nullptr) return nullptr;
                callArgs.push_back(boxed);
            }
            else if (param.IsInterface && !param.IsArrayView && !nv.TypeAndValue.IsInterface
                && IsCoreUniqueToRawPointer(nv, param))
            {
                callArgs.push_back(CreateCoreUniqueRawPointerCall(nv, param));
            }
            // An 'IA[]' parameter is a THIN view over fat elements, never a fat value itself, so
            // nothing binds to it by boxing - the direct-call door excludes views the same way.
            else if (param.IsInterface && !param.IsArrayView && !nv.TypeAndValue.IsInterface)
            {
                // Concrete struct/pointer -> interface fat ptr upconversion.
                // Reject a pointer-shaped source: it is not an instance of its element class.
                std::string argShape = DescribePointerShapedInterfaceSource(nv.TypeAndValue);
                if (!argShape.empty())
                {
                    LogRawError(FormatPointerShapedInterfaceUpcastError(
                        argShape, SpellType(*this, nv.TypeAndValue), SpellType(*this, param)));
                    return nullptr;
                }
                std::string structName = nv.TypeAndValue.TypeName;
                if (structName.empty() && nv.BaseType)
                {
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(nv.BaseType))
                        structName = st->getName().str();
                }
                auto vtable = GetOrCreateVTable(structName, param.TypeName);
                llvm::Value* argDataPtr = nullptr;
                if (nv.TypeAndValue.Pointer)
                {
                    argDataPtr = nv.Primary != nullptr ? nv.Primary : CreateLoad(nv.Storage);
                    // `q.m(new C())`: the box borrows an object only this statement owns.
                    if (!InterfaceCallMayRetainBondedArg(ifaceName, methodInfo->Name,
                            methodInfo->Parameters.size(), static_cast<unsigned>(i)))
                        RegisterBorrowedInterfaceArgTemp(nv, transferParams[i]);
                }
                else if (nv.Storage != nullptr)
                {
                    argDataPtr = nv.Storage;
                }
                else
                {
                    auto structTy = nv.BaseType ? nv.BaseType : GetType(nv.TypeAndValue);
                    auto tempAlloca = AllocaAtEntry(structTy, nullptr);
                    builder->CreateStore(nv.Primary, tempAlloca);
                    argDataPtr = tempAlloca;
                    // Same rule as the direct call: a borrowed boxed temp dies with the statement.
                    if (!param.IsMove && !param.IsAdopt && !param.IsOwningSink
                        && !OwningSinkConsumesConcrete(param)
                        && !InterfaceCallMayRetainBondedArg(ifaceName, methodInfo->Name,
                               methodInfo->Parameters.size(), static_cast<unsigned>(i)))
                        RegisterBorrowedOwningStructTempAt(nv, tempAlloca);
                }
                callArgs.push_back(BuildInterfaceFatValue(vtable, argDataPtr));
                if (param.IsMove)
                {
                    callArgs.back() = PrepareMoveInterfaceArg(ifaceName + "." + methodName, param, nv,
                                                              callArgs.back(), false);
                    if (callArgs.back() == nullptr) return nullptr;
                }
            }
            else if (param.IsInterface && nv.TypeAndValue.IsInterface)
            {
                // Interface -> interface: pass the fat struct by value, re-boxing on an upcast.
                llvm::Value* val = nv.Primary ? nv.Primary : CreateLoad(nv.Storage);
                if (!InterfaceCallMayRetainBondedArg(ifaceName, methodInfo->Name,
                        methodInfo->Parameters.size(), static_cast<unsigned>(i)))
                    RegisterBorrowedInterfaceArgTemp(nv, transferParams[i]);
                callArgs.push_back(ReboxInterfaceIfNeeded(val, nv.TypeAndValue.TypeName, param.TypeName));
                if (param.IsMove && PrepareMoveInterfaceArg(ifaceName + "." + methodName, param, nv,
                                                            val, false) == nullptr)
                    return nullptr;
            }
            else if (ParameterIsAliasByPointer(param))
            {
                // Same alias-borrow ABI as the direct call path (CreateOverloadedFunctionCall).
                callArgs.push_back(LowerAliasByPointerArg(nv, param));
            }
            else if (!param.Pointer && IsRawPointerToCoreUnique(nv, param))
            {
                // Interface vtable slots use the same by-value unique<T> ABI as direct calls;
                // construct the wrapper before passing the raw owning pointer to the slot.
                callArgs.push_back(CreateCoreUniqueFromRawPointerCall(nv, param));
            }
            else if (param.Pointer && IsCoreUniqueToRawPointer(nv, param))
            {
                // The mirror direction: a blessed unique<X> argument borrows to a raw X* slot
                // through get(), exactly as the direct call path lowers it.
                callArgs.push_back(CreateCoreUniqueRawPointerCall(nv, param));
            }
            else if (param.Pointer)
            {
                // Keep pointer arguments on the direct-call borrowing path: addressable values
                // pass their storage, while pointer values pass the pointer they already hold.
                llvm::Value* pointerArg = LowerPointerParamArg(nv);
                // A derived C++ class pointer (named, `&d`, a join, a fixed array or a row) moves
                // to the base subobject, as a direct call's argument does.
                const TypeAndValue source = CxxArrayArgumentPointer(nv, pointerArg);
                if (pointerArg != nullptr && source.Pointer && !param.IsAlias
                    && !param.IsCxxRefToPointer && IsCxxRecord(param.TypeName)
                    && IsCxxRecord(source.TypeName))
                    pointerArg = AdjustCxxPointerForStore(param, source, pointerArg,
                        std::format("parameter '{}' of '{}'", param.VariableName, displayMethod));
                callArgs.push_back(pointerArg);
            }
            else
            {
                // Scalar or by-value struct (string / user value struct). Reuse the normal
                // call path's lowering so a string literal becomes a %string by value rather
                // than a bare ptr. See LowerByValueArg (canonical path: CreateOverloadedFunctionCall).
                auto val = nv.Primary != nullptr ? nv.Primary : CreateLoad(nv.Storage);
                val = LowerByValueArg(val, param, nv);
                // An owning rvalue temp into a BORROWING slot: no implementation destroys it, so
                // it ends with the full expression, as on the direct path. Sinks take the temp.
                if (!transferParams[i].IsInterfaceSink)
                    RegisterBorrowedByValueArgTemp(nv, param);
                callArgs.push_back(val);
            }
            if (ParameterCarriesRawArrayCount(param))
                callArgs.push_back(RawArrayCountArgument(nv));
            paramCallArgIndexes.push_back(firstCallArg);
        }

        // Restore the virtual method result side-channel after any nested core constructor call.
        lastCallReturnType = methodInfo->ReturnType;
        lastCallReturnsOwned = false;
        lastCallReturnsAllocAlign = 0;

        llvm::Value* rawReturnCountSlot = nullptr;
        if (ReturnCarriesRawArrayCount(methodInfo->ReturnType))
        {
            rawReturnCountSlot = CreateRawArrayReturnCountSlot();
            callArgs.push_back(rawReturnCountSlot);
        }

        /*
         * An armed brace element capture defers the dispatch into the brace wrapper, as a direct
         * CFlat method call does: the vtable slot is the callable, the receiver's data pointer its
         * `void *` first argument, and a class prvalue temp crosses by address (caller destroys).
         */
        if (braceCallSite != nullptr && braceCallSite == pendingCxxBraceCallCaptureSite_
            && !pendingCxxBraceCallCaptureType_.empty() && cxxSretReturn
            && !cxxSretDestFromDeclaration && rawReturnCountSlot == nullptr
            && paramCallArgIndexes.size() == methodInfo->Parameters.size()
            && callArgNVs.size() == methodInfo->Parameters.size()
            && callArgs.size() == methodInfo->Parameters.size() + 2)
        {
            FunctionSymbol dispatch;
            dispatch.Function = nullptr;
            dispatch.ReturnType = methodInfo->ReturnType;
            dispatch.Parameters.push_back(receiver);
            dispatch.Parameters.insert(dispatch.Parameters.end(), transferParams.begin(),
                                       transferParams.end());
            dispatch.IsMethod = true;
            dispatch.Recipe = cxxSretRecipe;
            std::vector<NamedVariable> dispatchArguments;
            dispatchArguments.emplace_back();
            dispatchArguments.insert(dispatchArguments.end(), callArgNVs.begin(), callArgNVs.end());
            TypeAndValue signature;
            // An interface-level sink (move / unique / non-copyable by type) keeps the dispatch eager.
            bool capturable = std::none_of(transferParams.begin(), transferParams.end(),
                    [](const TypeAndValue& param) { return param.IsInterfaceSink; })
                && CxxBraceCallCaptureSignature(dispatch, dispatch.Parameters.size(),
                    pendingCxxBraceCallCaptureType_, signature, &dispatchArguments, true);
            // A class lvalue already sits in its copy temp above (caller-destroyed); any other
            // argument must cross as its own temp.
            for (size_t i = 0; capturable && i < methodInfo->Parameters.size(); ++i)
                if (CxxBraceCallClassTempParameter(dispatch, i + 1, &dispatchArguments)
                    && callArgs[paramCallArgIndexes[i]] != callArgNVs[i].Storage
                    && (methodInfo->Parameters[i].IsMove || transferParams[i].IsInterfaceSink
                        || !CxxBraceCallCopiedClassLvalue(callArgNVs[i],
                            ResolveTypeAlias(methodInfo->Parameters[i].TypeName))))
                    capturable = false;
            if (capturable)
            {
                // The sret temp is never built here: the wrapper constructs the element in place.
                UnregisterOwnedStructTemp(cxxSretDest);
                lastCxxRetTemp_ = nullptr;
                lastCxxRetValue_ = nullptr;
                lastLoweredRetTemp_ = nullptr;
                lastLoweredRetValue_ = nullptr;
                DeferredCxxBraceCall deferred;
                llvm::AllocaInst* callableSlot = AllocaAtEntry(
                    builder->getPtrTy(), nullptr, "cxx.brace.callable");
                builder->CreateStore(fnPtr, callableSlot);
                deferred.Callable.Primary = builder->CreateLoad(
                    builder->getPtrTy(), callableSlot, "cxx.brace.callable.value");
                deferred.Callable.BaseType = builder->getPtrTy();
                deferred.Callable.TypeAndValue = signature;
                deferred.Callable.TypeAndValue.VariableName.clear();
                deferred.Callable.IsRvalue = true;
                deferred.ReturnType = methodInfo->ReturnType;
                deferred.CallSite = braceCallSite;
                for (size_t i = 0; i < dispatch.Parameters.size(); ++i)
                {
                    NamedVariable argument;
                    argument.TypeAndValue = dispatch.Parameters[i];
                    argument.TypeAndValue.VariableName.clear();
                    argument.Primary = i == 0 ? dataPtr : callArgs[paramCallArgIndexes[i - 1]];
                    if (i == 0 || CxxBraceCallClassTempParameter(dispatch, i, &dispatchArguments))
                    {
                        argument.TypeAndValue.TypeName = i == 0 ? "void" : argument.TypeAndValue.TypeName;
                        argument.TypeAndValue.Pointer = true;
                        argument.TypeAndValue.PointerDepth = 1;
                        argument.TypeAndValue.ElemPointer = false;
                        argument.TypeAndValue.IsAlias = false;
                        argument.TypeAndValue.IsRvalueRef = false;
                        argument.TypeAndValue.IsOwningSink = false;
                        argument.TypeAndValue.IsConsumeInferredSink = false;
                    }
                    else if (argument.TypeAndValue.IsFunctionPointer && argument.Primary != nullptr
                        && argument.Primary->getType()->isPointerTy())
                    {
                        // The code address the dispatch passes, never a named designator.
                        llvm::AllocaInst* slot = AllocaAtEntry(builder->getPtrTy(), nullptr, "cxx.brace.fnptr");
                        builder->CreateStore(argument.Primary, slot);
                        argument.Primary = builder->CreateLoad(builder->getPtrTy(), slot, "cxx.brace.fnptr.value");
                    }
                    argument.BaseType = argument.Primary != nullptr ? argument.Primary->getType() : nullptr;
                    argument.IsRvalue = true;
                    deferred.Arguments.push_back(std::move(argument));
                }
                cxxBraceCallCaptures_.push_back(std::move(deferred));
                lastCallReturnType = methodInfo->ReturnType;
                return llvm::UndefValue::get(GetType(methodInfo->ReturnType));
            }
        }
        moveTransferConsumedTemps_.clear();
        if (userReceiver != nullptr && !consumeLog_.empty())
        {
            std::vector<TypeAndValue> boundParams(1);
            boundParams.front().TypeName = ifaceName;
            boundParams.front().Pointer = true;
            boundParams.insert(boundParams.end(), transferParams.begin(), transferParams.end());
            std::vector<NamedVariable> boundArgs{ *userReceiver };
            boundArgs.insert(boundArgs.end(), callArgNVs.begin(), callArgNVs.end());
            CheckConsumedCallArguments(boundParams, boundArgs, /*calleeIsMethod*/ true);
        }
        ApplyMoveParamTransfer(ifaceName + "." + methodName, transferParams, callArgNVs,
            true, false, true);
        {
            // Same in-order consume as a direct call, through the slot operand indexes.
            std::vector<llvm::Value*> paramOperands;
            for (size_t i = 0; i < paramCallArgIndexes.size(); ++i)
                paramOperands.push_back(paramCallArgIndexes[i] < callArgs.size()
                    ? callArgs[paramCallArgIndexes[i]] : nullptr);
            NoteTakenBoxes(callArgNVs, paramOperands);
            OwnMoveTupleArguments(transferParams, callArgNVs, paramOperands);
            NullAliasedUniqueByValueArgs(transferParams, callArgNVs, paramOperands);
            for (size_t i = 0; i < paramCallArgIndexes.size(); ++i)
                if (paramCallArgIndexes[i] < callArgs.size() && paramOperands[i] != nullptr)
                    callArgs[paramCallArgIndexes[i]] = paramOperands[i];
        }
        // The implementation is a CFlat method, so it may throw through: invoke when this frame
        // owes cleanup. Its pad leaves the sink arguments to the callee.
        unwindCallConsumedTemps_ = std::move(moveTransferConsumedTemps_);
        moveTransferConsumedTemps_.clear();
        auto* callResult = CreateCallOrInvoke(fnTy, fnPtr, callArgs, /*mayUnwind=*/true);
        // Name the dispatched slot so an escape walk can judge the receiver against every implementor.
        // An sret slot keeps a name of its own: the retain walk still reads it as unknown.
        if (auto* dispatchCall = llvm::dyn_cast<llvm::CallBase>(callResult))
            dispatchCall->setMetadata(cxxSretReturn ? "cflat.iface-dispatch-sret" : "cflat.iface-dispatch",
                llvm::MDNode::get(*context, {
                    llvm::MDString::get(*context, ifaceName), llvm::MDString::get(*context, methodInfo->Name),
                    llvm::MDString::get(*context, std::to_string(methodInfo->Parameters.size())) }));
        if (methodInfo->ReturnType.Pointer && !methodInfo->ReturnType.IsMove)
            callResult->setMetadata("cflat.borrowed-pointer-return", llvm::MDNode::get(*context, {}));
        unwindCallConsumedTemps_.clear();
        NoteMoveIfaceCall(callResult);
        // Dispatch has no body to prove the callee borrows; keep retained join-arm temps.
        DropRetainedJoinArmPtrTemps(callResult);
        if (cxxSretRecipe.hasLowering)
            ApplyAbiCallAttributes(callResult, cxxSretRecipe);
        llvm::Value* resultValue = callResult;
        const auto& rt = methodInfo->ReturnType;
        if (cxxSretReturn)
        {
            resultValue = CreateLoad(cxxSretDest);
            if (IsCFlatSretValue(methodInfo->ReturnType.TypeName))
            {
                lastLoweredRetValue_ = resultValue;
                nullConditionalTempResults_.push_back(resultValue);
            }
            else
                lastCxxRetValue_ = resultValue;
        }
        RegisterRawArrayCallResult(callResult, rawReturnCountSlot,
                                   methodInfo->ReturnType.AllocAlignValue,
                                   methodInfo->ReturnType.IsArrayView,
                                   methodInfo->ReturnType.IsMove,
                                   methodInfo->ReturnType.PointerDepth > 1
                                       && !methodInfo->ReturnType.IsArrayView);
        std::vector<llvm::Value*> aliasCallArgs;
        aliasCallArgs.reserve(methodInfo->Parameters.size());
        for (size_t i = 0; i < methodInfo->Parameters.size(); ++i)
        {
            const size_t argIndex = i < paramCallArgIndexes.size()
                ? paramCallArgIndexes[i] : callArgs.size();
            aliasCallArgs.push_back(argIndex < callArgs.size() ? callArgs[argIndex] : nullptr);
        }
        bool aliasStringTempMayOwn = TryAdoptAliasReturnStringTemp(resultValue, rt,
            rt.IsMove, rt.IsAlias, transferParams, aliasCallArgs, &callArgNVs);

        // An `adopt` parameter publishes an owned interface box into callee-managed storage.
        // The source remains readable, but its local teardown ownership is retired.
        for (size_t i = 0; i < methodInfo->Parameters.size() && i < callArgNVs.size(); i++)
        {
            if (!methodInfo->Parameters[i].IsAdopt) continue;
            const auto& arg = callArgNVs[i];
            bool ownedMoveInterface = arg.TypeAndValue.IsFatInterfaceValue()
                && arg.TypeAndValue.IsMove && arg.Storage == nullptr && arg.FieldName.empty();
            bool ownedInterfaceLocal = arg.OwnsInterfaceBox
                || arg.IsAdoptable
                || (arg.TypeAndValue.IsFatInterfaceValue() && arg.IsOwning && arg.TypeAndValue.IsMove);
            if (arg.TypeAndValue.IsUnique
                || (!ownedInterfaceLocal && !ownedMoveInterface)
                || (!arg.CallerName.empty() && !arg.FieldName.empty()))
                LogErrorMessage(
                    "call to '{}.{}': adopt parameter '{}' requires an owned interface local or "
                    "a move-returning interface result; "
                    "a unique local or borrowed interface cannot be adopted",
                    { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), methodName,
                      methodInfo->Parameters[i].VariableName });
            if (!arg.CallerName.empty())
            {
                SetVariableOwning(arg.CallerName, false);
                SetVariableOwnsInterfaceBox(arg.CallerName, false);
            }
        }

        // A `move` parameter on an INTERFACE method transfers ownership just as it does on a
        // direct call, so the caller's source must be nulled/marked-moved here too. Without this
        // the source keeps its owning flag and scope exit frees what the callee now owns.
        for (size_t i = 0; i < methodInfo->Parameters.size() && i < callArgNVs.size(); i++)
            DiagnoseExplicitMoveToBorrowParam(SpellType(*this, TypeAndValue{ .TypeName = ifaceName })
                + "." + methodName,
                transferParams[i], callArgNVs[i]);
        // BORSINK: a proven borrow at an interface method's `move T*` parameter.
        for (size_t i = 0; i < transferParams.size() && i < callArgNVs.size(); i++)
            if (transferParams[i].IsMove && transferParams[i].Pointer)
                RecordBorrowSink(ifaceName + "." + methodName, transferParams[i].VariableName,
                    callArgNVs[i].Primary);
        ApplyMoveParamTransfer(ifaceName + "." + methodName, transferParams, callArgNVs,
            true, false, false);

        // A temp's `unique` field handed to a PLAIN `T*` parameter of a VIRTUAL slot. Same point
        // in the sequence as the direct path's RecordTempUniqueFieldArgs, for the same reason.
        RecordTempUniqueFieldInterfaceArgs(resultValue, ifaceName, *methodInfo, callArgNVs);

        // Classify the virtual result's ownership exactly like the direct-call path
        // (CreateOverloadedFunctionCall): a 'move string' / 'move T*' / 'move <interface>'
        // return hands an owned value to the caller. Set the side-channel so a binding site
        // (decl-init / assignment / move-param / return) re-homes it and clears the flag; an
        // inline-used owned STRING result is registered for end-of-full-expression cleanup
        // (mirrors the direct path's RegisterOwnedStringTemp) so e.g. `tree.toJson().data()`
        // does not leak. Without this the virtual path left the result classified as a borrow.
        // Same argument-list retirement as the direct-call path: the result is a different value
        // than anything a `new`/`move` in the argument list produced.
        lastOwningResult = false;
        lastAllocAlignment = 0;
        // A core unique return owns like `move` (see the direct-call path).
        lastCallReturnsOwned = (rt.IsMove
            || aliasStringTempMayOwn
            || (!rt.IsAlias && IsCoreUniqueType(rt.TypeName)))
            && (rt.TypeName == "string" || rt.Pointer || rt.IsInterface
                || IsCoreUniqueType(rt.TypeName));
        if (lastCallReturnsOwned)
            RegisterOwnedReturnTemp(resultValue, ifaceName + "." + methodName, rt,
                                    !aliasStringTempMayOwn);
        lastCallReturnsAllocAlign = rt.AllocAlignValue;
        if (lastCallReturnsOwned
            && resultValue->getType() == llvm::StructType::getTypeByName(*context, "string"))
            RegisterOwnedStringTemp(resultValue);

        return resultValue;
    }

LLVMBackend::NamedVariable LLVMBackend::MakeStringLiteralNV(const std::string& text)
{
        NamedVariable nv;
        auto* rawPtr = CreateGlobalString("reflect_str", text);
        nv.Primary = WrapStringLiteralAsString(rawPtr);
        nv.TypeAndValue.TypeName = "string";
        return nv;
    }

void LLVMBackend::RegisterDestructor(const std::string& structName, llvm::Function* fn)
{
        dataStructures[structName].Destructor = fn;
    }

bool LLVMBackend::TypeHasDestructor(const std::string& structName) const
{
        auto it = dataStructures.find(structName);
        return it != dataStructures.end() && it->second.Destructor != nullptr;
    }

llvm::Value* LLVMBackend::GetTypeSizeBytes(llvm::Type* type)
{
        if (!type)
        {
            LogErrorMessage("GetTypeSizeBytes: null type pointer");
            return nullptr;
        }
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size = dl.getTypeAllocSize(type);
        return llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), size);
    }

llvm::Value* LLVMBackend::GetTypeAlignBytes(llvm::Type* type)
{
        if (!type)
        {
            LogErrorMessage("GetTypeAlignBytes: null type pointer");
            return nullptr;
        }
        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t align = dl.getABITypeAlign(type).value();
        return llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), align);
    }

uint64_t LLVMBackend::GetEffectiveAlignment(const DeclTypeAndValue& decl, llvm::Type* type)
{
        uint64_t a = 1;
        if (type && type->isSized())
            a = module->getDataLayout().getABITypeAlign(type).value();
        if (decl.UserAlignValue > a) a = decl.UserAlignValue;
        auto it = dataStructures.find(decl.TypeName);
        if (it != dataStructures.end() && it->second.UserRequestedAlignment > a)
            a = it->second.UserRequestedAlignment;
        return a;
    }

uint64_t LLVMBackend::GetEffectiveAlignmentForType(const std::string& typeName, llvm::Type* type)
{
        uint64_t a = 1;
        if (type && type->isSized())
            a = module->getDataLayout().getABITypeAlign(type).value();
        auto it = dataStructures.find(typeName);
        if (it != dataStructures.end() && it->second.UserRequestedAlignment > a)
            a = it->second.UserRequestedAlignment;
        return a;
    }

uint64_t LLVMBackend::GetEffectiveAllocSize(llvm::Type* type, uint64_t effAlign)
{
        if (!type || !type->isSized()) return 0;
        uint64_t sz = module->getDataLayout().getTypeAllocSize(type);
        if (effAlign <= 1) return sz;
        return (sz + effAlign - 1) / effAlign * effAlign;
    }

void LLVMBackend::RegisterStructInterfaces(const std::string& structName, const std::vector<std::string>& interfaces)
{
        dataStructures[structName].Interfaces = interfaces;
    }

std::vector<std::string> LLVMBackend::GetStructInterfaces(const std::string& structName) const
{
        auto it = dataStructures.find(structName);
        if (it == dataStructures.end()) return {};
        return it->second.Interfaces;
    }

void LLVMBackend::RegisterStructStaticInterfaces(const std::string& structName, const std::vector<std::string>& interfaces)
{
        dataStructures[structName].StaticInterfaces = interfaces;
    }

std::vector<std::string> LLVMBackend::GetStructStaticInterfaces(const std::string& structName) const
{
        auto it = dataStructures.find(structName);
        if (it == dataStructures.end()) return {};
        return it->second.StaticInterfaces;
    }

bool LLVMBackend::TypeHasCapability(const std::string& typeName, const std::string& ifaceName) const
{
        auto it = dataStructures.find(typeName);
        if (it == dataStructures.end()) return false;
        auto declares = [&](const std::vector<std::string>& list)
        {
            for (const auto& i : list)
                if (i == ifaceName || InterfaceInheritsFrom(i, ifaceName)) return true;
            return false;
        };
        return declares(it->second.StaticInterfaces) || declares(it->second.Interfaces);
    }

bool LLVMBackend::TypeImplementsInterface(const std::string& typeName, const std::string& ifaceName) const
{
        // An interface trivially satisfies a constraint to itself (e.g. arena_channel<IMessage>
        // uses IMessage as its payload type when constrained to IMessage).
        if (typeName == ifaceName && HasInterface(typeName)) return true;
        // Constraints share inherited-interface reachability; conversions still use nominal interfaces.
        return TypeHasCapability(typeName, ifaceName);
    }

void LLVMBackend::VerifyInterfaceImplementation(const std::string& structName, const std::string& interfaceName)
{
        const auto* ifaceMethods = FindInterface(interfaceName);
        if (ifaceMethods == nullptr)
        {
            // A C++ class in a base clause: a class derives from it only as a [cpp] struct.
            if (IsCxxRecord(interfaceName))
            {
                const bool qualified = interfaceName.find('.') != std::string::npos;
                TypeAndValue shownStruct;
                shownStruct.TypeName = structName;
                const std::string shown = SpellType(*this, shownStruct);
                if (qualified)
                    LogErrorMessage("'{}' is a C++ class, not an interface: declare '{}' as "
                        "'[cpp] struct {} : {}' to derive from it",
                        { interfaceName, shown, shown, interfaceName });
                else
                    LogErrorMessage("'{}' is a C++ class, not an interface: declare '{}' as "
                        "'[cpp] struct {} : {}'; a [cpp] base must be namespace-qualified",
                        { interfaceName, shown, shown, interfaceName });
                return;
            }
            TypeAndValue displayInterface;
            displayInterface.TypeName = interfaceName;
            LogErrorMessage("unknown interface{} '{}'", { ":", SpellType(*this, displayInterface) });
            return;
        }

        for (const auto& method : *ifaceMethods)
        {
            bool found = false;
            // A class may declare several overloads of the contract method that share the interface
            // method's name/type/arity but differ in ownership qualifiers (e.g. a `move` and a plain
            // 'set'). The class conforms if ANY of them satisfies the contract, so remember the first
            // signature-matching candidate to blame only if none conform.
            const FunctionSymbol* firstCandidate = nullptr;
            const FunctionSymbol* conforming = nullptr;
            const FunctionSymbol* returnMismatch = nullptr;
            bool anyConforms = false;
            auto funcIt = functionTable.find(method.Name);
            if (funcIt != functionTable.end())
            {
                for (const auto& sym : funcIt->second)
                {
                    // Expect: first param = structName*, remaining params match the interface method's params
                    if (sym.Parameters.size() != method.Parameters.size() + 1)
                        continue;
                    if (sym.Parameters[0].TypeName != structName || !sym.Parameters[0].Pointer)
                        continue;

                    bool paramsMatch = true;
                    for (int i = 0; i < (int)method.Parameters.size(); i++)
                    {
                        if (sym.Parameters[i + 1].TypeName != method.Parameters[i].TypeName ||
                            sym.Parameters[i + 1].ValuePointerDepth()
                                != method.Parameters[i].ValuePointerDepth())
                        {
                            paramsMatch = false;
                            break;
                        }
                    }

                    // A same-parameter overload that returns another type is not this method's
                    // implementation; remember it only to name the mismatch if nothing else matches.
                    if (paramsMatch && !InterfaceReturnTypeMatches(structName, method.ReturnType, sym.ReturnType))
                    {
                        if (!returnMismatch) returnMismatch = &sym;
                        continue;
                    }
                    // Selection matches on type alone; the ownership qualifiers are contract and are
                    // validated across all matching overloads below, accepting if any conforms.
                    if (paramsMatch)
                    {
                        found = true;
                        if (!firstCandidate) firstCandidate = &sym;
                        if (InterfaceMethodContractConforms(method, sym))
                        {
                            anyConforms = true;
                            conforming = &sym;
                            break;
                        }
                    }
                }
            }

            if (!found && returnMismatch != nullptr)
            {
                ReportInterfaceReturnMismatch(structName, interfaceName, method, *returnMismatch);
            }
            else if (!found)
            {
                LogErrorMessage("class '{}' does not implement '{}::{}'",
                    { SpellType(*this, TypeAndValue{ .TypeName = structName }),
                      SpellType(*this, TypeAndValue{ .TypeName = interfaceName }), method.Name });
            }
            else if (!anyConforms)
            {
                // No overload agrees with the contract; report the ownership mismatch against the
                // first signature-matching candidate so the diagnostic names a real overload.
                VerifyInterfaceMethodContract(structName, interfaceName, method, *firstCandidate);
            }
            // #10: the implementer of a const interface method must be read-only.
            if (found && method.IsConst)
                RecordConstInterfaceImplementer(conforming ? *conforming : *firstCandidate,
                                                structName, interfaceName, method.Name);
        }

        auto sdIt = dataStructures.find(structName);
        if (sdIt != dataStructures.end())
            VerifyInterfaceFields(structName, interfaceName, sdIt->second.StructFields);
    }

llvm::Function* LLVMBackend::SynthesizeReflectFunction(const std::string& structName)
{
        auto compiler = this;
        TypeAndValue displayStruct;
        displayStruct.TypeName = structName;

        // Guard: if already synthesized, return existing function
        if (compiler->synthesizedReflectFunctions.count(structName))
        {
            if (auto fn = compiler->module->getFunction("__reflect_" + structName))
                return fn;
        }

        // Insert into set before emitting body (handles A->B->A cycles)
        compiler->synthesizedReflectFunctions.insert(structName);

        // Lookup struct
        auto it = compiler->dataStructures.find(structName);
        if (it == compiler->dataStructures.end())
        {
            LogErrorMessage("reflect: unknown struct '{}'", { SpellType(*compiler, displayStruct) });
            return nullptr;
        }
        auto& sd = it->second;
        if (!sd.StructType)
        {
            LogErrorMessage("reflect: struct '{}' has no LLVM type", { SpellType(*compiler, displayStruct) });
            return nullptr;
        }
        if (sd.IsUnion)
        {
            LogErrorMessage("reflect is not supported on union type '{}'", { SpellType(*compiler, displayStruct) });
            return nullptr;
        }

        // Save builder state (includes currentFunction, currentSubprogram); the guard restores
        // on every exit, including a thrown LogError.
        BuilderStateGuard savedState(compiler);

        // Build parameter types
        TypeAndValue objParam;
        objParam.TypeName = structName;
        objParam.Pointer = true;
        objParam.VariableName = "obj";

        TypeAndValue visitorParam;
        visitorParam.TypeName = "IReflector";
        visitorParam.IsInterface = true;
        visitorParam.IsInterfacePointer = false;
        visitorParam.Pointer = true;
        visitorParam.VariableName = "visitor";

        TypeAndValue voidReturn;
        voidReturn.TypeName = "void";

        // Create function definition
        std::string fnName = "__reflect_" + structName;
        auto* fn = compiler->CreateFunctionDefinition(fnName, voidReturn, {objParam, visitorParam});
        if (!fn)
        {
            LogErrorMessage("reflect: failed to create function for '{}'", { SpellType(*compiler, displayStruct) });
            return nullptr;
        }
        fn->setLinkage(llvm::Function::InternalLinkage);

        // Retrieve parameters
        // obj is a pointer argument
        llvm::Value* objPtr = fn->getArg(0);

        // visitor fat-ptr alloca (created by createFunctionBlock)
        llvm::Value* visitorAlloca = nullptr;
        if (!compiler->stackNamedVariable.empty())
        {
            auto& topFrame = compiler->stackNamedVariable.back();
            auto frameIt = topFrame.functionArgument.find("visitor");
            if (frameIt != topFrame.functionArgument.end())
                visitorAlloca = frameIt->second.Storage;
        }
        if (!visitorAlloca)
        {
            LogErrorMessage("reflect: failed to retrieve visitor alloca");
            return fn;
        }

        // Emit per-field code
        for (size_t i = 0; i < sd.StructFields.size(); i++)
        {
            const auto& field = sd.StructFields[i];

            // Synthetic bitfield storage slots (`__bfN`) are not user-visible;
            // the named bitfields they pack are emitted from sd.Bitfields below.
            // Synthetic `__padN` alignment slots are not user-visible either.
            if (field.IsBitfieldStorage || field.IsPadding) continue;

            // Skip [Private] fields
            bool isPrivate = false;
            for (const auto& ann : field.Annotations)
            {
                if (ann.Name == "Private")
                {
                    isPrivate = true;
                    break;
                }
            }
            if (isPrivate) continue;

            std::string displayName = field.VariableName;

            // GEP to field
            auto* gep = compiler->CreateCxxFieldGEP(sd, objPtr, (unsigned)i,
                field.VariableName + "_ptr");

            // Dispatch on field type
            std::string typeName = field.TypeName;
            bool isPtr = field.Pointer;
            bool isInterface = field.IsInterface;

            // Integer types
            if (typeName == "int" || typeName == "i8" || typeName == "i16" || typeName == "i32"
                || typeName == "i64" || typeName == "u8" || typeName == "u16" || typeName == "u32"
                || typeName == "u64")
            {
                if (!isPtr && !isInterface)
                {
                    auto* raw = compiler->builder->CreateLoad(compiler->GetType(field), gep);
                    auto* widened = compiler->Upconvert(raw, compiler->builder->getInt64Ty(),
                        field.IsUnsignedInteger() != -1);
                    auto nameNV = compiler->MakeStringLiteralNV(displayName);
                    NamedVariable intNV;
                    intNV.Primary = widened;
                    intNV.TypeAndValue.TypeName = "i64";
                    compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitInt",
                        {nameNV, intNV});
                }
            }
            // Bool type
            else if (typeName == "bool" && !isPtr && !isInterface)
            {
                auto* raw = compiler->builder->CreateLoad(compiler->GetType(field), gep);
                auto nameNV = compiler->MakeStringLiteralNV(displayName);
                NamedVariable boolNV;
                boolNV.Primary = raw;
                boolNV.TypeAndValue.TypeName = "bool";
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitBool",
                    {nameNV, boolNV});
            }
            // Float / double types
            else if ((typeName == "float" || typeName == "double" || typeName == "longdouble") && !isPtr && !isInterface)
            {
                llvm::Value* raw = compiler->builder->CreateLoad(compiler->GetType(field), gep);
                // visitFloat takes double, so widen a 'float' field instead of narrowing.
                if (typeName == "float")
                    raw = compiler->builder->CreateFPCast(raw, compiler->builder->getDoubleTy());
                auto nameNV = compiler->MakeStringLiteralNV(displayName);
                NamedVariable floatNV;
                floatNV.Primary = raw;
                floatNV.TypeAndValue.TypeName = "double";
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitFloat",
                    {nameNV, floatNV});
            }
            // String type
            else if (typeName == "string" && !isPtr && !isInterface)
            {
                auto nameNV = compiler->MakeStringLiteralNV(displayName);
                NamedVariable strNV;
                strNV.Storage = gep;
                strNV.TypeAndValue.TypeName = "string";
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitString",
                    {nameNV, strNV});
            }
            // Struct value type (nested struct)
            else if (!isPtr && !isInterface && compiler->dataStructures.count(typeName))
            {
                compiler->SynthesizeReflectFunction(typeName);
                auto nameNV = compiler->MakeStringLiteralNV(displayName);
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "beginObject",
                    {nameNV});

                // Call __reflect_FieldType(gep, visitor)
                auto* nestedFn = compiler->module->getFunction("__reflect_" + typeName);
                if (nestedFn)
                {
                    compiler->builder->CreateCall(nestedFn->getFunctionType(), nestedFn, {gep, visitorAlloca});
                }

                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "endObject", {});
            }
            // Struct pointer (nested struct reference)
            else if (isPtr && !isInterface && compiler->dataStructures.count(typeName))
            {
                compiler->SynthesizeReflectFunction(typeName);
                auto* ptrVal = compiler->builder->CreateLoad(compiler->GetType(field), gep);
                auto* ptrType = llvm::cast<llvm::PointerType>(ptrVal->getType());
                auto* isNull = compiler->builder->CreateICmpEQ(ptrVal,
                    llvm::ConstantPointerNull::get(ptrType));

                auto* thenBB = compiler->CreateBasicBlock("reflect_null", fn);
                auto* elseBB = compiler->CreateBasicBlock("reflect_obj", fn);
                auto* mergeBB = compiler->CreateBasicBlock("reflect_merge", fn);
                compiler->builder->CreateCondBr(isNull, thenBB, elseBB);

                // null branch: visitNull
                compiler->builder->SetInsertPoint(thenBB);
                auto nameNV = compiler->MakeStringLiteralNV(displayName);
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitNull", {nameNV});
                compiler->builder->CreateBr(mergeBB);

                // non-null branch: beginObject + recurse + endObject
                compiler->builder->SetInsertPoint(elseBB);
                nameNV = compiler->MakeStringLiteralNV(displayName);
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "beginObject", {nameNV});
                auto* nestedFn2 = compiler->module->getFunction("__reflect_" + typeName);
                if (nestedFn2)
                {
                    auto* visitorVal = compiler->builder->CreateLoad(compiler->GetFatPtrType(),
                        visitorAlloca);
                    compiler->builder->CreateCall(nestedFn2->getFunctionType(), nestedFn2,
                        {ptrVal, visitorVal});
                }
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "endObject", {});
                compiler->builder->CreateBr(mergeBB);

                compiler->builder->SetInsertPoint(mergeBB);
            }
            // list<T>*, dictionary<K,V>*, void*, function, interface => skip (Phase 2+)
        }

        // Emit named bitfields from the side-table. These are not in StructFields
        // (only their __bfN storage slots are), so they need their own pass.
        for (const auto& bf : sd.Bitfields)
        {
            // Skip [Private] bitfields
            bool isPrivate = false;
            for (const auto& ann : bf.Annotations)
            {
                if (ann.Name == "Private") { isPrivate = true; break; }
            }
            if (isPrivate) continue;

            const auto& storageField = sd.StructFields[bf.StorageFieldIndex];
            auto* storageTy = compiler->GetType(storageField);
            auto* storagePtr = compiler->builder->CreateStructGEP(sd.StructType, objPtr,
                bf.StorageFieldIndex, bf.Name + "_bf_ptr");
            auto* word = compiler->LoadBitfieldWord(storagePtr, storageTy);

            unsigned w = bf.BitWidth;
            unsigned off = bf.BitOffset;
            unsigned storageBits = (unsigned)word->getType()->getIntegerBitWidth();

            llvm::Value* extracted;
            if (bf.IsUnsigned || bf.TypeName == "bool")
            {
                auto* shr = compiler->builder->CreateLShr(word,
                    llvm::ConstantInt::get(word->getType(), off));
                uint64_t mask = (w == 64) ? ~uint64_t(0) : ((uint64_t(1) << w) - 1);
                extracted = compiler->builder->CreateAnd(shr,
                    llvm::ConstantInt::get(word->getType(), mask));
            }
            else
            {
                unsigned leftShift = storageBits - w - off;
                auto* shl = compiler->builder->CreateShl(word,
                    llvm::ConstantInt::get(word->getType(), leftShift));
                extracted = compiler->builder->CreateAShr(shl,
                    llvm::ConstantInt::get(word->getType(), storageBits - w));
            }

            auto nameNV = compiler->MakeStringLiteralNV(bf.Name);

            if (bf.TypeName == "bool")
            {
                // Truncate to i1 for visitBool.
                auto* asBool = compiler->builder->CreateICmpNE(extracted,
                    llvm::ConstantInt::get(extracted->getType(), 0));
                NamedVariable boolNV;
                boolNV.Primary = asBool;
                boolNV.TypeAndValue.TypeName = "bool";
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitBool",
                    {nameNV, boolNV});
            }
            else
            {
                auto* widened = compiler->Upconvert(extracted,
                    compiler->builder->getInt64Ty(), bf.IsUnsigned);
                NamedVariable intNV;
                intNV.Primary = widened;
                intNV.TypeAndValue.TypeName = "i64";
                compiler->CallInterfaceMethod(visitorAlloca, "IReflector", "visitInt",
                    {nameNV, intNV});
            }
        }

        // Emit return
        compiler->builder->CreateRetVoid();

        // Pop stack frame
        if (!compiler->stackNamedVariable.empty())
            compiler->stackNamedVariable.pop_back();

        return fn;
    }
