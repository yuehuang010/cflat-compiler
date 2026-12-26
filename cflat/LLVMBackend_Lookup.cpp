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
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <functional>

#if defined(__APPLE__)
// Step 3 (macOS self-contained link): harvest libSystem's exported symbols from
// the live dyld shared cache to synthesize a linker stub, so -o needs no SDK.
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <cstring>
#include <sys/sysctl.h>
#endif

// ---- Definitions moved out of LLVMBackend.h (Lookup) ----

bool LLVMBackend::IsKnownTypeName(const std::string& name) const
{
        static const std::unordered_set<std::string> scalars = {
            "void", "char", "i8", "u8", "c8", "short", "i16", "u16", "c16", "int", "i32", "u32", "uint", "c32",
            "long", "ulong", "i64", "u64", "longlong", "ulonglong", "i128", "u128", "wchar", "float", "double", "longdouble", "bool", "va_list", "auto" };
        if (scalars.count(name)) return true;
        std::string resolved = ResolveTypeAlias(name);
        return enumBackingTypes.count(resolved) > 0 || resolved != name
            || HasInterface(resolved) || dataStructures.count(resolved) > 0
            || !ResolveEnumTypeName(name).empty();
    }

/*
 * Decode a raw `simd<T,N>` spelling into its element type and lane count. The declarator path
 * records those two facts directly from the parse tree; a NAME-keyed position (cast target,
 * lambda parameter, tuple element, closure signature component) only ever sees this text, so
 * this is where the special form re-enters the type system. Returns false for any other name.
 */
bool DecodeSimdSpelling(const std::string& text, std::string& elemOut, uint64_t& lanesOut)
{
    static const std::string kPrefix = "simd<";
    if (!text.starts_with(kPrefix) || text.back() != '>') return false;
    std::string inner = text.substr(kPrefix.size(), text.size() - kPrefix.size() - 1);
    // Split on the LAST top-level comma: the element type can itself carry brackets.
    int depth = 0;
    size_t comma = std::string::npos;
    for (size_t i = 0; i < inner.size(); i++)
    {
        if (inner[i] == '<' || inner[i] == '(') depth++;
        else if (inner[i] == '>' || inner[i] == ')') depth--;
        else if (inner[i] == ',' && depth == 0) comma = i;
    }
    if (comma == std::string::npos) return false;
    std::string elem = inner.substr(0, comma);
    std::string lanes = inner.substr(comma + 1);
    auto trim = [](std::string& s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    };
    trim(elem); trim(lanes);
    if (elem.empty() || lanes.empty()) return false;
    try
    {
        size_t pos = 0;
        lanesOut = std::stoull(lanes, &pos, 0);
        if (pos != lanes.size()) return false;
    }
    catch (...)
    {
        return false;
    }
    if (lanesOut < 2 || lanesOut > 64 || (lanesOut & (lanesOut - 1)) != 0)
        return false;
    elemOut = elem;
    return true;
}

/*
 * A FIXED array indexes by its OWN element, so every door that judges an element must see it as
 * the view it decays to. A fixed array spells the element's star in `Pointer` ('int*[2]') where a
 * view spells the same depth in `ElemPointer`, so the depth is carried over - without that carry
 * every 'T*[N]' reads as a 'T' element. A simd value is not an element source.
 */
bool LLVMBackend::ReshapeFixedArrayAsView(LLVMBackend::TypeAndValue& typeAndValue) const
{
        if (typeAndValue.IsArrayView || typeAndValue.ConstArraySize == 0 || typeAndValue.IsSimd)
            return false;
        typeAndValue.ElemPointer = typeAndValue.ElemPointer || typeAndValue.Pointer;
        typeAndValue.Pointer = false;
        typeAndValue.IsArrayView = true;
        return true;
}

// Spells a function-value view's element as 'function<...>', with '*' for its element star.
static std::string SpellFunctionValueElement(const LLVMBackend& compiler,
                                             const LLVMBackend::TypeAndValue& view)
{
    LLVMBackend::TypeAndValue element = view;
    element.IsArrayView = false;
    element.ConstArraySize = 0;
    element.AliasArraySize = 0;
    element.Pointer = false;
    element.ElemPointer = false;
    element.PointerDepth = 0;
    return std::format("function<{}>{}", compiler.FuncPtrSpellingOf(element),
                       view.ElemPointer ? "*" : "");
}

/*
 * A view SOURCE indexes by its ELEMENT, so binding it to a destination whose element differs
 * strides and loads with the wrong shape (silent garbage, or a raw verifier failure when the
 * loaded kind changes). Proves the difference before rejecting: the ELEMENT pointer depth, or -
 * for a view destination only - the element's lowered llvm type. A plain `T*` destination is the
 * one-way `T[] -> T*` decay, where a differing element NAME is the long-standing byte/scalar
 * reinterpret idiom (`u8* p = intView;`) and only a depth change is proven broken.
 */
bool LLVMBackend::ArrayViewElementMismatch(const LLVMBackend::TypeAndValue& dest,
                                           const LLVMBackend::TypeAndValue& rawSrc,
                                           std::string& destElement, std::string& srcElement) const
{
        auto elementDepth = [](const LLVMBackend::TypeAndValue& type) {
            if (type.IsArrayView) return type.ElementPointerDepth();
            if (type.Pointer) return std::max(type.ValuePointerDepth() - 1, 0);
            return type.ElementPointerDepth();
        };
        auto spellElement = [&](const LLVMBackend::TypeAndValue& type) {
            const std::string base = type.TypeName.empty() ? "T" : type.TypeName;
            return base + std::string(elementDepth(type), '*');
        };
        // A FIXED array binds to a VIEW destination by decaying to its own view, so it indexes by
        // its own element too. Scoped to a view destination: the one-way 'T[] -> T*' decay keeps
        // its own byte/scalar reinterpret rules, and a simd value is not an element source.
        LLVMBackend::TypeAndValue shapedSrc = rawSrc;
        if (dest.IsArrayView) ReshapeFixedArrayAsView(shapedSrc);
        // A 2-D row decays to the view of its element too, so `long[] v = m[1]` judges its element.
        if (dest.IsArrayView && rawSrc.IsFixedArrayRow())
        {
            shapedSrc.ElemPointer = shapedSrc.ElemPointer || shapedSrc.Pointer;
            shapedSrc.Pointer = false;
            shapedSrc.IsArrayView = true;
            shapedSrc.ConstArraySize = rawSrc.Rare.get().ConstInnerDimensions.front();
        }
        const LLVMBackend::TypeAndValue& src = shapedSrc;
        if (!src.IsArrayView) return false;
        if (!dest.IsArrayView && !dest.Pointer) return false;
        // An interface destination reboxes a SCALAR through its own gate, so it does not index by
        // the view's element. A view destination is not reboxed per element - see below.
        if (dest.IsInterface && !dest.IsArrayView) return false;
        if (dest.IsInterface)
        {
            // No rebox is emitted per view element, so every element must ALREADY carry this
            // interface's fat pointer. Unproven (unnamed) elements are accepted, not rejected.
            if (dest.TypeName.empty() || src.TypeName.empty()) return false;
            if (elementDepth(dest) == elementDepth(src) && dest.TypeName == src.TypeName) return false;
            destElement = spellElement(dest);
            srcElement = spellElement(src);
            return true;
        }
        // A function-value view indexes by its element star alone; its signature is ranked elsewhere.
        // A function-value parameter may carry only its encoded `cfn$...` name, not the flag.
        const bool destFn = dest.IsFunctionPointer || IsThinMangledClosure(dest.TypeName);
        const bool srcFn = src.IsFunctionPointer || IsThinMangledClosure(src.TypeName);
        if (destFn && srcFn && dest.IsArrayView && dest.ElemPointer != src.ElemPointer)
        {
            destElement = SpellFunctionValueElement(*this, dest);
            srcElement = SpellFunctionValueElement(*this, src);
            return true;
        }
        if (destFn || srcFn) return false;
        // 'void*' is the universal address destination - it never indexes by an element.
        if (dest.TypeName == "void") return false;

        // The DEPTH axis needs no name: an unnamed loaded view value still records its element
        // star, and a pointer element against a value element is proven either way.
        bool depthDiffers = elementDepth(dest) != elementDepth(src);
        bool nameDiffers = false;
        if (dest.IsArrayView && !depthDiffers
            && !dest.TypeName.empty() && !src.TypeName.empty() && dest.TypeName != src.TypeName)
        {
            // Compare the LOWERED element type, so 'int'/'i32'/'u32', an alias and an enum all
            // read as the same representation. GetType does NOT return null on an unknown name -
            // it reports "unknown type" and hands back void - so gate on the silent lookup first.
            if (IsKnownTypeName(dest.TypeName) && IsKnownTypeName(src.TypeName))
            {
                const std::string destCanonical = ResolveTypeAlias(dest.TypeName);
                const std::string srcCanonical = ResolveTypeAlias(src.TypeName);
                const std::string destIntegerIdentity = CanonicalCIntegerIdentity(destCanonical);
                const std::string srcIntegerIdentity = CanonicalCIntegerIdentity(srcCanonical);
                LLVMBackend::TypeAndValue destInteger;
                destInteger.TypeName = destCanonical;
                LLVMBackend::TypeAndValue srcInteger;
                srcInteger.TypeName = srcCanonical;
                const bool sameIntegerSignedness = (destInteger.IsUnsignedInteger() != -1)
                    == (srcInteger.IsUnsignedInteger() != -1);
                // Keep representation-compatible signed/unsigned views as the existing accept-set requires.
                const bool cIntegerIdentityDiffers = !destIntegerIdentity.empty()
                    && !srcIntegerIdentity.empty() && destIntegerIdentity != srcIntegerIdentity
                    && sameIntegerSignedness;
                LLVMBackend::TypeAndValue destBase;
                destBase.TypeName = dest.TypeName;
                LLVMBackend::TypeAndValue srcBase;
                srcBase.TypeName = src.TypeName;
                llvm::Type* destType = GetType(destBase, nullptr, false);
                llvm::Type* srcType = GetType(srcBase, nullptr, false);
                nameDiffers = cIntegerIdentityDiffers
                    || (destType != nullptr && srcType != nullptr && destType != srcType);
            }
        }
        if (!depthDiffers && !nameDiffers) return false;

        // 'T' stands in when a loaded value carries no declared name; the star half is always known.
        destElement = spellElement(dest);
        srcElement = spellElement(src);
        return true;
    }

// Spellings the grammar reserves as primitive type keywords: no user declaration can carry them.
static bool IsKeywordPrimitiveSpelling(const std::string& name)
{
    static const std::unordered_set<std::string_view> keywords = {
        "void", "char", "short", "int", "long", "float", "double",
        "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
    };
    return name.size() <= 6 && keywords.count(std::string_view(name)) != 0;
}

// The primitive keyword GetType lowers `name` to. Dispatches on the length first, so a
// struct name costs one switch and every compare has a constant size.
enum class PrimitiveKeyword : uint8_t { None, Void, I8, I16, I32, I64, I128, Long, WChar, Float, Double, Bool, VaList, Auto };
static PrimitiveKeyword ClassifyPrimitiveKeyword(std::string_view n)
{
    using K = PrimitiveKeyword;
    switch (n.size())
    {
    case 2: return n == "i8" || n == "u8" || n == "c8" ? K::I8 : K::None;
    case 3:
        if (n == "int" || n == "i32" || n == "u32" || n == "c32") return K::I32;
        if (n == "i16" || n == "u16" || n == "c16") return K::I16;
        return n == "i64" || n == "u64" ? K::I64 : K::None;
    case 4:
        if (n == "void") return K::Void;
        if (n == "char") return K::I8;
        if (n == "uint") return K::I32;
        if (n == "i128" || n == "u128") return K::I128;
        if (n == "long") return K::Long;
        if (n == "bool") return K::Bool;
        return n == "auto" ? K::Auto : K::None;
    case 5:
        if (n == "short") return K::I16;
        if (n == "ulong") return K::Long;
        if (n == "wchar") return K::WChar;
        return n == "float" ? K::Float : K::None;
    case 6: return n == "double" ? K::Double : K::None;
    case 7: return n == "va_list" ? K::VaList : K::None;
    case 10: return n == "longdouble" ? K::Double : K::None;
    default: return K::None;
    }
}

void LLVMBackend::TouchWaitingInstance(const std::string& name) const
{
        if (!gts.drainWaitingInstance || gts.pendingInstantiations.empty() || name.empty())
            return;
        gts.drainWaitingInstance(name);
}

void LLVMBackend::TouchWaitingLayout(llvm::Type* type) const
{
        while (type != nullptr && type->isArrayTy())
            type = llvm::cast<llvm::ArrayType>(type)->getElementType();
        if (auto* st = type != nullptr ? llvm::dyn_cast<llvm::StructType>(type) : nullptr; st != nullptr && st->hasName())
        {
            // A deferred C++ pointee shell is completed at the first layout consumer (sizeof, GEP,
            // by-value local); comparisons and pointer-only uses never reach this query.
            if (!deferredCxxPointerPointees_.empty() && st->isOpaque())
                const_cast<LLVMBackend*>(this)->RequestDeferredCxxPointerPointee(st->getName().str());
            TouchWaitingInstance(st->getName().str());
        }
}

llvm::Type* LLVMBackend::GetType(const LLVMBackend::TypeAndValue& typeAndValue, llvm::Type* autoType, bool allowPointer) const
{
        if (typeAndValue.IsFunctionPointer)
        {
            llvm::Type* fnPtrType = typeAndValue.IsThinFnPtr()
                ? BuildThinFnPtrType(typeAndValue)
                : GetClosureFatPtrType();
            // A C++ reference to a function-pointer object crosses as the address of that
            // pointer. The ordinary function<> value remains the bare callback pointer.
            if (typeAndValue.Pointer && typeAndValue.IsCxxRefToPointer
                && (typeAndValue.IsAlias || typeAndValue.IsRvalueRef))
                return llvm::PointerType::getUnqual(fnPtrType);
            // A 'function<T>[N]' (or 'Lambda<T>[N]') array needs the same outer array wrap
            // every other type gets; the bare scalar type under-sizes the alloca.
            uint64_t fnOuterDim = typeAndValue.ConstArraySize;
            if (fnOuterDim > 0)
            {
                llvm::Type* inner = fnPtrType;
                const auto& fnInnerDims = typeAndValue.Rare.get().ConstInnerDimensions;
                for (int i = (int)fnInnerDims.size() - 1; i >= 0; i--)
                    inner = llvm::ArrayType::get(inner, fnInnerDims[i]);
                return llvm::ArrayType::get(inner, fnOuterDim);
            }
            return fnPtrType;
        }

        llvm::Type* type = nullptr;
        const auto& typeName = typeAndValue.TypeName;

        // Resolve enum type names to their backing type if registered. The enum may be reached
        // through an alias (`using D = Dir;`) or spelled unqualified from inside its namespace,
        // so go through the scoped/alias walk rather than a bare exact-key lookup.
        std::string resolvedTypeName = typeName;
        // A keyword primitive spelling (int, double, u8, i64, ...) that no enum, alias, struct
        // or interface registered under that exact name at file scope resolves to itself: skip
        // the scoped alias / enum / interface walks, which allocate candidate lists per call.
        bool plainPrimitive = false;
        if (currentNamespace_.empty() && IsKeywordPrimitiveSpelling(typeName))
        {
            plainPrimitive = enumBackingTypes.find(typeName) == enumBackingTypes.end()
                && typeAliases.find(typeName) == typeAliases.end()
                && dataStructures.find(typeName) == dataStructures.end()
                && interfaceTable.find(typeName) == interfaceTable.end()
                && gts.genericInterfaceInstances.count(typeName) == 0;
            if (plainPrimitive)
                for (const auto& frame : aliasScopeStack_)
                    if (frame.typeAliases.find(typeName) != frame.typeAliases.end())
                    {
                        plainPrimitive = false;
                        break;
                    }
        }
        if (!resolvedTypeName.empty() && !plainPrimitive)
        {
            auto it = enumBackingTypes.find(resolvedTypeName);
            if (it != enumBackingTypes.end())
                resolvedTypeName = it->second;
            else if (std::string enumKey = ResolveEnumTypeName(resolvedTypeName); !enumKey.empty())
                resolvedTypeName = enumBackingTypes.at(enumKey);
        }
        // `simd<T,N>` is a builtin special form recognised by the DECLARATOR path, which records
        // it as element type + lane count. Every other position resolves a type by NAME and hands
        // us the raw spelling, which names no registered type - decode it here so a cast target, a
        // lambda parameter and a tuple/signature component lower exactly as a declaration does.
        bool simdFromSpelling = false;
        uint64_t simdSpellingLanes = 0;
        if (std::string simdElem;
            !plainPrimitive && DecodeSimdSpelling(resolvedTypeName, simdElem, simdSpellingLanes))
        {
            resolvedTypeName = simdElem;
            simdFromSpelling = true;
        }
        // Resolve user-defined type aliases. A pointer alias (using Handle = void*) keeps its
        // trailing stars in the stored string; peel them into a local pointer-depth count and
        // OR it onto the typeAndValue pointer flags below (storage stays string-shaped).
        int aliasPtrDepth = 0;
        std::vector<uint64_t> aliasArrayDims;  // outer dimension first, from an array alias
        if (!resolvedTypeName.empty() && !plainPrimitive
            && !TypeAliasLeavesUnchanged(resolvedTypeName, LeafName(resolvedTypeName)))
        {
            std::string aliasedName = ResolveTypeAlias(resolvedTypeName);
            if (aliasedName != resolvedTypeName)
            {
                resolvedTypeName = aliasedName;
                // Array brackets are outermost in the stored string ("int*[3]"); peel them first.
                std::vector<uint64_t> rev;
                while (!resolvedTypeName.empty() && resolvedTypeName.back() == ']')
                {
                    size_t open = resolvedTypeName.rfind('[');
                    if (open == std::string::npos) break;
                    std::string num = resolvedTypeName.substr(open + 1, resolvedTypeName.size() - open - 2);
                    if (num.empty() || num.find_first_not_of("0123456789") != std::string::npos) break;
                    rev.push_back(std::strtoull(num.c_str(), nullptr, 10));
                    resolvedTypeName.erase(open);
                }
                for (auto rit = rev.rbegin(); rit != rev.rend(); ++rit) aliasArrayDims.push_back(*rit);
                while (!resolvedTypeName.empty() && resolvedTypeName.back() == '*')
                {
                    resolvedTypeName.pop_back();
                    aliasPtrDepth++;
                }
            }
        }
        // Namespace-relative type reference: a bare "_SystemInfo" inside namespace
        // os.windows resolves to "os.windows._SystemInfo". Only accept a resolution
        // that names a type, so a sibling function never hijacks a type name.
        // -1 = unknown; else HasInterface(resolvedTypeName) for the current spelling.
        int resolvedIsInterface = -1;
        if (!resolvedTypeName.empty() && !plainPrimitive
            && dataStructures.find(resolvedTypeName) == dataStructures.end())
        {
            resolvedIsInterface = HasInterface(resolvedTypeName) ? 1 : 0;
            if (resolvedIsInterface == 0)
            {
                std::string nsResolved = ResolveQualifiedName(resolvedTypeName);
                if (nsResolved != resolvedTypeName
                    && (dataStructures.count(nsResolved) || HasInterface(nsResolved)))
                {
                    resolvedTypeName = nsResolved;
                    resolvedIsInterface = -1;
                }
            }
        }

        const bool isComparisonCategory = !StdOrderingCategoryOf(resolvedTypeName).empty();
        // Type lookup needs imported layout, while members are demanded at their use sites.
        // resolvedTypeName is final; hoist the struct/interface map lookups once.
        auto dsIt = dataStructures.find(resolvedTypeName);
        if (!registeringCxxProjection_ && !typeAndValue.Pointer && !typeAndValue.ElemPointer
            && aliasPtrDepth == 0 && dsIt != dataStructures.end())
        {
            const_cast<LLVMBackend*>(this)->EnsureCxxRecordProjected(resolvedTypeName, false);
            dsIt = dataStructures.find(resolvedTypeName); // the projection may rehash the table
        }
        // A generic interface instantiation lowers to a fat pointer even before its interfaceTable
        // entry exists (the forward-ref scan materializes signatures first).
        bool isInterface = !plainPrimitive
                        && ((resolvedIsInterface >= 0 ? resolvedIsInterface == 1
                                                      : HasInterface(resolvedTypeName))
                            || (!gts.genericInterfaceInstances.empty()
                                && gts.genericInterfaceInstances.count(resolvedTypeName) > 0));
        bool skipPointerWrap = false;

        const PrimitiveKeyword primitive = ClassifyPrimitiveKeyword(resolvedTypeName);
        if (primitive == PrimitiveKeyword::Void) { type = builder->getVoidTy(); }
        else if (primitive == PrimitiveKeyword::I8) { type = builder->getInt8Ty(); }
        else if (primitive == PrimitiveKeyword::I16) { type = builder->getInt16Ty(); }
        else if (primitive == PrimitiveKeyword::I32) { type = builder->getInt32Ty(); }
        else if (primitive == PrimitiveKeyword::I64) { type = builder->getInt64Ty(); }
        else if (primitive == PrimitiveKeyword::I128) { type = builder->getInt128Ty(); }
        // `long`/`ulong` are the target's native C long: i32 on Windows (LLP64), i64 on LP64.
        else if (primitive == PrimitiveKeyword::Long)
            { type = (longBits_ == 32) ? builder->getInt32Ty() : builder->getInt64Ty(); }
        else if (primitive == PrimitiveKeyword::WChar)
            { type = (wcharBits_ == 16) ? builder->getInt16Ty() : builder->getInt32Ty(); }
        else if (primitive == PrimitiveKeyword::Float) { type = builder->getFloatTy(); }
        else if (primitive == PrimitiveKeyword::Double) { type = builder->getDoubleTy(); }
        else if (primitive == PrimitiveKeyword::Bool) { type = builder->getInt1Ty(); }
        else if (primitive == PrimitiveKeyword::VaList) { type = llvm::PointerType::getUnqual(*context); }
        else if (primitive == PrimitiveKeyword::Auto && autoType != nullptr) { type = autoType; }
        else
        {
            // Check if it is an interface type first
            if (isInterface)
            {
                auto* fatTy = GetFatPtrType();
                if (typeAndValue.ElemPointer)
                    type = cflat_llvm::PointerTo(cflat_llvm::PointerTo(fatTy)); // {i8*,i8*}** (T* where T=IFace*)
                // An `IFace[]` array view is a thin pointer to a run of fat structs, so it lowers
                // like `IFace*`; without this it would lower to the bare struct and every GEP fails.
                else if (allowPointer && (typeAndValue.IsInterfacePointer || typeAndValue.IsArrayView))
                    type = cflat_llvm::PointerTo(fatTy);                 // {i8*,i8*}* (T* where T=IFace, or T=IFace*)
                else
                    type = fatTy;                                 // {i8*,i8*}  (bare fat ptr)
                // The arms above already encode every pointer level an interface can have, so the
                // generic wrap below must not run; only the array wrap at the tail still applies.
                skipPointerWrap = true;
            }
            else
            {
                // A THIN encoded closure (list<function<T>> element, Box<function<T>> field) is a
                // bare code pointer with no struct backing - lower it as `function<T>` lowers.
                const TypeAndValue* thinEnc = GetEncodedClosureType(resolvedTypeName);
                if (thinEnc != nullptr && thinEnc->IsThinFnPtr())
                {
                    type = BuildThinFnPtrType(*thinEnc);
                }
                else if (dsIt != dataStructures.end())
                {
                    type = dsIt->second.StructType;
                }
                // A comparison category whose record is not demanded yet (an overload parameter of an
                // imported <compare> function) is the one signed byte the C ABI passes it.
                else if (isComparisonCategory)
                {
                    type = builder->getInt8Ty();
                }
                else
                {
                    std::string genericKey = resolvedTypeName;
                    if (!IsGenericTemplateKey(genericKey))
                        genericKey = ResolveGenericTemplateBase(genericKey);

                    const std::vector<std::string>* typeParams = nullptr;
                    if (IsGenericTemplateKey(genericKey))
                    {
                        auto structParams = gts.genericStructTypeParams.find(genericKey);
                        if (structParams != gts.genericStructTypeParams.end())
                            typeParams = &structParams->second;
                        else
                        {
                            auto interfaceParams = gts.genericInterfaceTypeParams.find(genericKey);
                            if (interfaceParams != gts.genericInterfaceTypeParams.end())
                                typeParams = &interfaceParams->second;
                        }
                    }

                    if (typeParams != nullptr && !typeParams->empty())
                    {
                        TypeAndValue displayType;
                        displayType.TypeName = resolvedTypeName;
                        const std::string displayName = SpellType(*this, displayType);
                        LogGenericTypeArgsRequired(displayName, *typeParams);
                    }
                    else
                    {
                        TypeAndValue displayType;
                        displayType.TypeName = resolvedTypeName;
                        const std::string formed = SpellType(*this, displayType);
                        // B4: a clashed unnamed-namespace enum name is not unknown but ambiguous.
                        if (const std::string clash = CxxClashedAnonEnumRefusal(resolvedTypeName); !clash.empty())
                            LogError(clash);
                        else if (!ReportArrayViewInstantiationFailure(formed))
                            LogErrorMessage("unknown type '{}'", { formed });
                    }
                    type = builder->getVoidTy();
                }
            }
        }

        // simd<T,N> -> LLVM <N x T> vector primitive. Wrap before pointer wrapping so
        // simd<float,8>* lowers to <8 x float>*. Element must be a numeric scalar.
        if (typeAndValue.IsSimd || simdFromSpelling)
        {
            uint64_t lanes = typeAndValue.IsSimd ? typeAndValue.SimdLanes : simdSpellingLanes;
            if (lanes == 0)
                return type;  // malformed lane count already reported; avoid a 0-width vector
            bool numeric = type->isFloatTy() || type->isDoubleTy()
                || (type->isIntegerTy() && !type->isIntegerTy(1));
            // simd<bool,N> (i1 lanes) is the mask type: the result of a vector comparison and the
            // first argument of simd<T,N>.select. It is a valid simd element even though it is not
            // an arithmetic scalar (you cannot + - * / a mask, but you can store and select with it).
            bool isMask = type->isIntegerTy(1);
            if (!numeric && !isMask)
            {
                LogErrorMessage("simd element type must be a numeric scalar "
                    "({}, {}, {}, {}) or {} for a mask, got '{}'",
                    { "i8..i128", "u8..u128", "float", "double", "bool",
                      SpellType(*this, TypeAndValue{ .TypeName = resolvedTypeName }) });
                return type;
            }
            type = llvm::FixedVectorType::get(type, static_cast<unsigned>(lanes));
        }

        // Apply pointer wrapping to get the element type before array wrapping.
        // This ensures char*[3] -> [3 x ptr] not [3 x i8].
        // aliasPtrDepth folds in a pointer alias's stars (using Handle = void* -> 1) so a call
        // site that passes the un-stripped alias name still lowers correctly.
        bool wantPointer = typeAndValue.Pointer || aliasPtrDepth >= 1;
        bool wantElemPointer = typeAndValue.ElemPointer || aliasPtrDepth >= 2
            || (typeAndValue.Pointer && aliasPtrDepth >= 1);
        if (allowPointer && wantPointer && !skipPointerWrap)
        {
            // Note: LLVM doesn't have void ptr, instead use i8 ptr.
            if (type->isVoidTy())
                type = cflat_llvm::PointerTo(builder->getInt8Ty());
            else
                type = cflat_llvm::PointerTo(type);
            if (wantElemPointer)
                type = cflat_llvm::PointerTo(type);
        }

        // Prefer the explicit ConstArraySize set by the declaration handler; fall back to an
        // array alias's dims (using Vec3 = float[3]) for call sites that pass only the alias name
        // (sizeof(Vec3), a parameter of type Vec3) and never run the per-declarator finalization.
        uint64_t outerDim = typeAndValue.ConstArraySize;
        const std::vector<uint64_t>* innerDims = &typeAndValue.Rare.get().ConstInnerDimensions;
        std::vector<uint64_t> aliasInner;
        if (outerDim == 0 && !aliasArrayDims.empty())
        {
            outerDim = aliasArrayDims[0];
            aliasInner.assign(aliasArrayDims.begin() + 1, aliasArrayDims.end());
            innerDims = &aliasInner;
        }
        if (outerDim > 0)
        {
            // Build from innermost to outermost: T[N1][N2] -> [N1 x [N2 x T]]
            llvm::Type* inner = type;
            for (int i = (int)innerDims->size() - 1; i >= 0; i--)
                inner = llvm::ArrayType::get(inner, (*innerDims)[i]);
            return llvm::ArrayType::get(inner, outerDim);
        }

        return type;
    }

// A temporary attributed to a live variable (`k.toString()` keeps `k` as its owner name) is
// not consumable: the move transfer would mark that variable moved.
bool LLVMBackend::IsConsumableTemporary(const NamedVariable& arg) const
{
        if (!arg.IsRvalue && !IsOwnedTempValue(arg)) return false;
        return arg.CallerName.empty() || FindVariableStorage(arg.CallerName).Storage == nullptr;
    }

bool LLVMBackend::IsRvalueReferenceArgument(const NamedVariable& arg) const
{
        return arg.IsExplicitMove || IsConsumableTemporary(arg);
}

bool LLVMBackend::IsCopyDeletedCxxLvalue(const NamedVariable& arg) const
{
        const std::string& type = arg.TypeAndValue.TypeName;
        if (type.empty() || arg.TypeAndValue.Pointer || arg.IsExplicitMove
            || IsCxxRvalueReferenceArgument(arg))
            return false;
        if (IsCppStructName(type)) return true;
        const CxxClassInfo* info = GetCxxClassInfo(type);
        return info != nullptr && info->hasDeletedCopyCtor;
}

std::string LLVMBackend::CxxDeletedCopyMessage(const NamedVariable& arg,
                                               const std::string& paramName,
                                               const std::string& functionName,
                                               bool moveRemedy) const
{
        if (std::string why = NullConditionalCopyRefusal(arg.TypeAndValue.TypeName, arg.Storage); !why.empty())
            return why;
        std::string shown = SpellDiagnosticType(*this, arg.TypeAndValue);
        if (arg.TypeAndValue.Rare.get().DiagnosticTypeName.empty() && !arg.CallerName.empty())
            for (auto frame = stackNamedVariable.rbegin(); frame != stackNamedVariable.rend(); ++frame)
                if (const auto* found = frame->FindVisibleLocal(arg.CallerName);
                    found != nullptr && !found->TypeAndValue.Rare.get().DiagnosticTypeName.empty())
                {
                    shown = found->TypeAndValue.Rare.get().DiagnosticTypeName;
                    break;
                }
        if (moveRemedy)
            return std::format("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                               "constructor is deleted - pass 'move x' or a temporary",
                               shown, paramName, functionName);
        return std::format("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                           "constructor is deleted", shown, paramName, functionName);
}

bool LLVMBackend::FindRefusedCxxCopySink(const std::string& receiverType,
                                         const std::string& memberName,
                                         const std::vector<NamedVariable>& args,
                                         size_t& argIndex, std::string& paramName,
                                         std::string& refusalCause, bool& rvalueSibling,
                                         bool requireRefusal) const
{
        rvalueSibling = false;
        refusalCause.clear();
        auto record = cxxRecordEntries_.find(receiverType);
        if (record == cxxRecordEntries_.end()) return false;
        for (size_t i = 0; i < args.size(); ++i)
        {
            if (!IsCopyDeletedCxxLvalue(args[i])) continue;
            std::string argSpelling;
            if (!CxxSpellingForCflatType(args[i].TypeAndValue.TypeName, argSpelling)) continue;
            const std::string wanted = "const " + argSpelling + " &";
            for (const auto& member : Pin(record->second.members))
            {
                if (member.name != memberName
                    || (requireRefusal && !member.bindRefusal.starts_with("cannot be instantiated")
                        && !cxxConstructorBodyRefusals_.contains(member.linkageName))
                    || member.paramTypes.size() != args.size() + 1
                    || member.paramTypes[i + 1] != wanted
                    || !CxxDiagnosticBlamesCopyOf(member.refusalCause, argSpelling))
                    continue;
                argIndex = i;
                paramName = i + 1 < member.paramNames.size() ? member.paramNames[i + 1]
                                                             : std::string();
                if (paramName.empty()) paramName = std::format("parameter {}", i + 1);
                refusalCause = member.refusalCause;
                // A T&& sibling exists; the caller decides whether it is bound.
                rvalueSibling = std::any_of(record->second.members.begin(),
                    record->second.members.end(), [&](const auto& other) {
                        return other.name == memberName
                            && other.paramTypes.size() == args.size() + 1
                            && other.paramTypes[i + 1].ends_with("&&");
                    });
                return true;
            }
        }
        return false;
}

std::string LLVMBackend::CxxFirstDiagnosticLine(const std::string& diagnostics) const
{
        const size_t end = diagnostics.find('\n');
        std::string line = diagnostics.substr(0, end);
        const size_t error = line.find(": error: ");
        if (error == std::string::npos) return line;
        const size_t column = line.rfind(':', error - 1);
        if (column == std::string::npos) return line;
        const size_t row = line.rfind(':', column - 1);
        if (row == std::string::npos) return line;
        const std::string filename = line.substr(0, row);
        if (column == 0 || filename.empty()
            || (filename.front() != '/' && filename.find('\\') == std::string::npos))
            return line;
        const size_t slash = filename.find_last_of("/\\");
        const std::string basename = slash == std::string::npos ? filename : filename.substr(slash + 1);
        const std::string lineNumber = line.substr(row + 1, column - row - 1);
        if (lineNumber.empty() || !std::all_of(lineNumber.begin(), lineNumber.end(),
                                               [](unsigned char c) { return std::isdigit(c); }))
            return line;
        return basename + ":" + lineNumber + line.substr(error);
}

bool LLVMBackend::CxxDiagnosticBlamesCopyOf(const std::string& diagnostics,
                                            const std::string& cxxSpelling) const
{
        if (diagnostics.empty() || cxxSpelling.empty()) return false;
        // A pair<K, V> is copied member by member: clang names K's (or V's) constructor.
        std::vector<std::string> classes{ cxxSpelling };
        if (cxxSpelling.starts_with("std::pair<") && cxxSpelling.ends_with(">"))
        {
            const std::string inner = cxxSpelling.substr(10, cxxSpelling.size() - 11);
            int depth = 0;
            size_t start = 0;
            for (size_t i = 0; i <= inner.size(); ++i)
            {
                if (i < inner.size() && inner[i] == '<') ++depth;
                else if (i < inner.size() && inner[i] == '>') --depth;
                else if (i == inner.size() || (inner[i] == ',' && depth == 0))
                {
                    std::string part = inner.substr(start, i - start);
                    while (!part.empty() && part.front() == ' ') part.erase(0, 1);
                    if (!part.empty()) classes.push_back(part);
                    start = i + 1;
                }
            }
        }
        size_t begin = 0;
        while (begin < diagnostics.size())
        {
            size_t end = diagnostics.find('\n', begin);
            if (end == std::string::npos) end = diagnostics.size();
            const std::string line = diagnostics.substr(begin, end - begin);
            begin = end + 1;
            if (line.find("copy constructor") == std::string::npos
                && line.find("deleted") == std::string::npos)
                continue;
            for (const std::string& cls : classes)
                for (const char* prefix : { "", "const ", "struct ", "class ", "const struct ",
                                            "const class " })
                    if (line.find("'" + std::string(prefix) + cls + "'") != std::string::npos)
                        return true;
            if (cxxSpelling.starts_with("std::pair<") && line.find("std::pair<") != std::string::npos
                && line.find("copy constructor") != std::string::npos)
            {
                auto normalizePair = [](const std::string& value) {
                    std::string normalized;
                    for (size_t i = 0; i < value.size(); ++i)
                    {
                        if (value.compare(i, 6, "const ") == 0) { i += 5; continue; }
                        if (!std::isspace(static_cast<unsigned char>(value[i])))
                            normalized += value[i];
                    }
                    return normalized;
                };
                if (normalizePair(line).find(normalizePair(cxxSpelling)) != std::string::npos)
                    return true;
            }
        }
        return false;
}

// A refused member taking the receiver's element (or map pair) by const reference: its
// refusal is the element's deleted copy, which the call site reports once it sees the argument.
bool LLVMBackend::IsCxxElementCopySinkRefusal(const std::string& receiverType,
                                              const std::string& memberName) const
{
        // Only the template route sees the arguments; without it the refusal must speak now.
        if (!HasCxxFunctionTemplateMember(receiverType, memberName)) return false;
        auto record = cxxRecordEntries_.find(receiverType);
        if (record == cxxRecordEntries_.end()) return false;
        const std::string& owner = record->second.canonicalCtype;
        const size_t open = owner.find('<');
        if (open == std::string::npos || !owner.ends_with(">")) return false;
        const std::string ownerArgs = owner.substr(open + 1, owner.size() - open - 2);
        for (const auto& member : Pin(record->second.members))
        {
            if (member.name != memberName
                || !member.bindRefusal.starts_with("cannot be instantiated"))
                continue;
            for (size_t i = 1; i < member.paramTypes.size(); ++i)
            {
                // `const E &` or by-value E, with E the receiver's element (a map's pair).
                std::string referent = member.paramTypes[i];
                if (referent.starts_with("const ") && referent.ends_with(" &"))
                    referent = referent.substr(6, referent.size() - 8);
                else if (referent.ends_with("&") || referent.ends_with("*"))
                    continue;
                std::string element = referent;
                if (element.starts_with("std::pair<") && element.ends_with(">"))
                    element = element.substr(10, element.size() - 11);
                if (element.starts_with("const ")) element = element.substr(6);
                if (element.empty() || !ownerArgs.starts_with(element)
                    || (ownerArgs.size() != element.size() && ownerArgs[element.size()] != ','))
                    continue;
                // Clang must have named E's copy as the failure.
                if (CxxDiagnosticBlamesCopyOf(member.refusalCause, referent)) return true;
            }
        }
        return false;
}

bool LLVMBackend::IsCxxRvalueRefClassResult(const NamedVariable& nv) const
{
        const TypeAndValue& t = nv.TypeAndValue;
        if (!t.IsRvalueRef || !t.Pointer || t.ElemPointer || t.IsCxxRefToPointer) return false;
        if (nv.Storage != nullptr || nv.Primary == nullptr || !nv.Primary->getType()->isPointerTy())
            return false;
        return IsCxxRecord(t.TypeName);
}

bool LLVMBackend::IsCxxMacroGlobalName(const std::string& name)
{
        // Identity, not spelling: a local of the same name shadows the macro and is no macro.
        if (FindVariableStorage(name).Storage != nullptr) return false;
        // An implicit-this field resolves before globals, so it shadows the macro too.
        if (HasMemberVariable(name)) return false;
        auto it = globalNamedVariable.find(name);
        return it != globalNamedVariable.end() && it->second != nullptr
            && cxxMacroGlobalNames_.count(it->second->getName().str()) != 0;
}

bool LLVMBackend::IsCxxRvalueReferenceArgument(const NamedVariable& arg) const
{
        if (arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr) return true;
        // A wrapped CFlat closure: a variable crosses as its own slot, anything else as a temporary.
        if (!arg.RareFields.get().CxxClosureSignature.empty()) return !arg.CxxClosureBorrowed;
        // Rvalue-ness must be PROVEN. Without argument provenance nothing is proven, and an
        // argument that has addressable storage or came back as a reference is an lvalue.
        // An imported integer-zero macro expands to an integer literal prvalue in C++.
        if (IsNullPointerConstantArgument(arg, true)) return true;
        // Every imported macro constant, and a `?:` joining two of them, is a C++ prvalue.
        if (arg.IsCxxMacroGlobal || arg.IsCxxMacroJoin) return true;
        if (arg.IsExplicitMove) return true;
        // A bit-field is an lvalue with no address: it never binds an rvalue reference.
        if (arg.IsBitfieldLvalue) return false;
        // The preserved header-global provenance outranks value-capture flags: the named object is an lvalue.
        if (IsCxxFoldedConstObject(arg)) return false;
        if (IsCxxRvalueRefClassResult(arg)) return true;
        llvm::Value* storage = arg.Storage;
        if (storage == nullptr && !arg.CallerName.empty())
            storage = FindVariableStorage(arg.CallerName).Storage;
        if (IsCxxEnumeratorPrvalueStorage(storage)) return true;
        if (arg.IsRvalue && arg.TypeAndValue.Pointer) return true;
        if (arg.IsRvalue && arg.TypeAndValue.IsRvalueRef) return true;
        if (arg.IsRvalue && IsConsumableTemporary(arg)) return true;
        if (arg.IsRvalue)
        {
            if (arg.Storage != nullptr) return false;
            if (!arg.CallerName.empty() && FindVariableStorage(arg.CallerName).Storage != nullptr)
                // `-b` and `!k` keep the operand's name, but the computed scalar is a temporary.
                return llvm::isa_and_nonnull<llvm::BinaryOperator, llvm::UnaryOperator, llvm::CmpInst,
                                             llvm::CastInst>(arg.Primary)
                    && (arg.Primary->getType()->isIntegerTy() || arg.Primary->getType()->isFloatingPointTy());
            return true;
        }
        if (IsRvalueReferenceArgument(arg)) return true;
        if (arg.TypeAndValue.IsAlias) return false;   // a reference-returning call result
        if (storage == nullptr) return true;          // nothing addressable behind it
        // Storage alone is not enough: a conversion keeps the SOURCE variable's slot while its
        // value is a temporary. An lvalue's value is read from that very slot.
        if (llvm::isa<llvm::PHINode>(storage)) return false;   // a '?:' join of addresses
        // An unsized (incomplete) C++ class has no loadable value: its read is poison, and only the
        // address binds. Addressable storage behind that poison read is an lvalue (`*p`, `T& f()`).
        if (llvm::isa_and_nonnull<llvm::PoisonValue>(arg.Primary) && arg.BaseType != nullptr
            && arg.BaseType->isStructTy() && !arg.BaseType->isSized())
            return false;
        if (arg.Primary == nullptr || arg.Primary == storage) return false;
        // A read of a const global folds to its initializer (no load): still the lvalue object.
        if (auto* constGlobal = llvm::dyn_cast<llvm::GlobalVariable>(storage);
            constGlobal != nullptr && constGlobal->isConstant() && constGlobal->hasInitializer()
            && arg.Primary == constGlobal->getInitializer())
            return false;
        auto* load = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
        return load == nullptr || load->getPointerOperand() != storage;
}

/*
 * POSITIVE proof that a scalar call argument is an lvalue a C++ `T&` may bind: the front end
 * classified it as an lvalue designator (or a call returning `T&`), it is not flagged rvalue, and
 * its value was loaded from its own storage in this very expression. No name lookup.
 */
bool LLVMBackend::IsProvenCxxScalarLvalue(const NamedVariable& arg, bool thinFnPtrSlot) const
{
        if (arg.CxxLvalueKind == 3 || arg.IsExplicitMove) return false;
        // An imported integer-zero macro is a literal prvalue, as IsCxxRvalueReferenceArgument says.
        if (IsNullPointerConstantArgument(arg, true)) return false;
        if (arg.IsCxxMacroGlobal || arg.IsCxxMacroJoin) return false;
        if (arg.IsBitfieldLvalue) return true;
        if (IsCxxIntStoredNarrow(arg, arg.BaseType)) return false;
        if (IsRvalueReferenceArgument(arg)) return false;
        // A function<> value is a function pointer VALUE in C++, and the extractor cannot spell
        // `R (*&)(A)`; a caller passing the slot as `void *` opts in (thinFnPtrSlot).
        if (!thinFnPtrSlot && arg.TypeAndValue.IsThinFnPtr()) return false;
        /*
         * A call is an lvalue only through a `T&` result (its IsRvalue marks the call itself):
         * an alias, or a value loaded from the very pointer the call returned.
         */
        if (arg.CxxLvalueKind == 2)
        {
            if (arg.TypeAndValue.IsAlias) return true;
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
            return load != nullptr && llvm::isa<llvm::CallBase>(load->getPointerOperand())
                && (arg.Storage == nullptr || arg.Storage == load->getPointerOperand());
        }
        // A folded header const global is an lvalue even where a caller did not retain its syntax category.
        if (IsCxxFoldedConstObject(arg)) return true;
        if (arg.IsRvalue) return false;
        if (arg.TypeAndValue.IsAlias) return true;
        if (arg.CxxLvalueKind == 0) return false;
        if (arg.Storage == nullptr) return false;
        // An imported enumerator is a prvalue in C++ ([expr.prim.id.unqual]); its global is no object.
        if (IsCxxEnumeratorPrvalueStorage(arg.Storage)) return false;
        if (llvm::isa<llvm::PHINode>(arg.Storage)) return true;   // a '?:' join of addresses
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
        return load != nullptr && load->getPointerOperand() == arg.Storage;
}

bool LLVMBackend::MaterializeCxxInt(NamedVariable& arg)
{
        if (arg.Primary == nullptr && arg.Storage != nullptr && IsCxxIntStoredNarrow(arg, arg.BaseType))
            arg.Primary = builder->CreateLoad(arg.BaseType, arg.Storage);
        if (arg.Primary == nullptr || !IsCxxIntStoredNarrow(arg, arg.Primary->getType())) return false;
        arg.ArithNarrowWidth = static_cast<uint8_t>(arg.Primary->getType()->getIntegerBitWidth());
        arg.Primary = builder->CreateSExt(arg.Primary, builder->getInt32Ty());
        arg.BaseType = arg.Primary->getType();
        arg.TypeAndValue = TypeAndValue{ .TypeName = "int" };
        arg.InferSourceTypeName = "int";
        arg.Storage = nullptr;
        arg.CallerName.clear();
        arg.CxxLvalueKind = 0;
        arg.IsRvalue = true;
        return true;
}

bool LLVMBackend::IsFoldedConstGlobalRead(const NamedVariable& arg) const
{
        auto* constGlobal = llvm::dyn_cast_or_null<llvm::GlobalVariable>(arg.Storage);
        return constGlobal != nullptr && constGlobal->isConstant() && constGlobal->hasInitializer()
            && arg.Primary == constGlobal->getInitializer() && !arg.IsRvalue && arg.CxxLvalueKind != 0
            && !arg.IsExplicitMove && !IsCxxEnumeratorPrvalueStorage(constGlobal);
}

bool LLVMBackend::IsCxxReferenceParameter(const FunctionSymbol& candidate, size_t index) const
{
        if (!candidate.IsCxx || candidate.UniqueName.starts_with("__cflat_udc_")) return false;
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (!spelling.empty()) return spelling.find('&') != std::string::npos;
        return index < candidate.Parameters.size()
            && (candidate.Parameters[index].IsRvalueRef
                || candidate.Parameters[index].IsCxxRefToPointer);
}

std::string LLVMBackend::CxxReferenceParameterSpelling(const FunctionSymbol& candidate,
                                                       size_t index) const
{
        if (!candidate.IsCxx || candidate.UniqueName.starts_with("__cflat_udc_")) return {};
        // A default-argument wrapper takes a PREFIX of its declaration's parameters: same spelling.
        const std::string declared = candidate.UniqueName.starts_with("__cflat_dflt_")
            ? CxxDeclarationLinkageName(candidate.UniqueName) : candidate.UniqueName;
        for (const std::string* linkage : { &candidate.UniqueName, &declared })
        {
            if (auto rawIt = cxxFunctionSignatures_.find(candidate.SourceName);
                rawIt != cxxFunctionSignatures_.end())
                for (const auto& raw : rawIt->second)
                    if (raw.linkageName == *linkage
                        && index < raw.paramSpellings.size())
                        return raw.paramSpellings[index];
            if (auto spelling = cxxFunctionParameterSpellingsByLinkage_.find(*linkage);
                spelling != cxxFunctionParameterSpellingsByLinkage_.end()
                && index < spelling->second.size())
                return spelling->second[index];
            for (const auto* record : CxxRecordsWithMemberLinkage(*linkage))
                for (const auto& method : Pin(record->second.members))
                    if (method.linkageName == *linkage
                        && index < method.paramTypes.size())
                        return method.paramTypes[index];
            for (const auto& [className, info] : cxxClasses_)
                for (const auto& ctor : info.constructors)
                {
                    if (ctor.linkageName == *linkage && index < ctor.paramSpellings.size())
                        return ctor.paramSpellings[index];
                }
            if (declared == candidate.UniqueName) break;
        }
        return {};
}

LLVM_ATTRIBUTE_NOINLINE LLVMBackend::CxxPointerReferenceInfo
LLVMBackend::CxxPointerReferenceProperties(const FunctionSymbol& candidate, size_t index,
                                            const TypeAndValue& param) const
{
        CxxPointerReferenceInfo info;
        if (!candidate.IsCxx || (candidate.IsMethod && index == 0)) return info;
        info.IsReference = param.IsCxxRefToPointer;
        info.IsConstReference = param.CxxConstRef();
        return info;
}

bool LLVMBackend::IsCxxTopLevelConstTypeAlias(const std::string& name) const
{
        return cxxTopLevelConstTypeAliases_.count(name) != 0;
}

bool LLVMBackend::CxxReferenceArgumentMatches(const TypeAndValue& param,
                                               const NamedVariable& arg) const
{
        if (!param.Pointer && !param.IsAlias) return false;
        if (param.IsCxxRefToPointer)
            return arg.TypeAndValue.Pointer
                && (arg.BaseType == nullptr || arg.BaseType == GetType(param));
        if (param.IsRvalueRef && param.ElemPointer && arg.TypeAndValue.Pointer)
        {
            auto referent = param;
            referent.ElemPointer = false;
            referent.Pointer = true;
            referent.PointerDepth = 1;
            referent.IsAlias = false;
            referent.IsRvalueRef = false;
            return arg.BaseType != nullptr && GetType(referent) == arg.BaseType;
        }
        if (param.IsRvalueRef && !param.ElemPointer && !arg.TypeAndValue.Pointer)
        {
            TypeAndValue referent = param;
            referent.Pointer = referent.IsAlias = referent.IsRvalueRef = false;
            referent.PointerDepth = 0;
            if (referent.IsPrimitive() && arg.TypeAndValue.IsPrimitive()
                && ClassifyScalarArgConversion(arg, referent) == ScalarArgConversion::Widen)
                return true; // a standard conversion materializes a temporary for T&&
        }
        // A C++ signature can expand a typedef while the CFlat argument keeps the alias identity.
        // Compare their canonical foreign spellings so the same specialization matches either way.
        if (!arg.TypeAndValue.Pointer && !arg.TypeAndValue.TypeName.empty()
            && !param.TypeName.empty())
        {
            std::string paramSpelling;
            std::string argSpelling;
            if (CxxSpellingForCflatType(param.TypeName, paramSpelling)
                && CxxSpellingForCflatType(arg.TypeAndValue.TypeName, argSpelling)
                && SqueezeCxxSpelling(paramSpelling) == SqueezeCxxSpelling(argSpelling))
                return true;
        }
        if (arg.Storage == nullptr && arg.BaseType != nullptr
            && !arg.BaseType->isStructTy()
            && !IsForeignCxxClassWithConstructors(param.TypeName)
            && llvm::isa_and_nonnull<llvm::Constant>(arg.Primary))
            return true;
        if (arg.TypeAndValue.Pointer) return false;
        // A scalar value without a slot binds no `T&` of any width: converted, it is a temporary too.
        if (param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef() && arg.Storage == nullptr
            && !IsForeignCxxClassWithConstructors(param.TypeName) && arg.Primary != nullptr
            && (arg.Primary->getType()->isIntegerTy() || arg.Primary->getType()->isFloatingPointTy()))
            return true;
        if (!param.TypeName.empty() && param.TypeName == arg.TypeAndValue.TypeName)
            return true;
        TypeAndValue referent = param;
        referent.DropCxxRef();
        referent.Pointer = false;
        referent.ElemPointer = false;
        referent.PointerDepth = 0;
        referent.IsAlias = false;
        referent.IsRvalueRef = false;
        return arg.BaseType != nullptr && GetType(referent) == arg.BaseType;
}

int LLVMBackend::ScoreMoveAgreement(const std::vector<NamedVariable>& arguments, const FunctionSymbol& candidate) const
{
        int moveScore = 0;
        auto pi = candidate.Parameters.begin();
        for (const auto& arg : arguments)
        {
            if (pi == candidate.Parameters.end()) break;
            // Explicit moves and temporaries prefer consuming overloads where a borrow would copy an aggregate.
            // A brace built for the call is a temporary too: `add({ ... })` takes `add(move T)`.
            bool argIsRValue = (IsConsumableTemporary(arg) || arg.IsCFlatBraceInitTemp)
                && !arg.TypeAndValue.Pointer
                && (arg.IsOwningString || arg.IsOwningStruct
                    || IsDataStructure(arg.TypeAndValue.TypeName));
            bool argOwning = arg.IsExplicitMove || argIsRValue;
            if (pi->IsMove == argOwning)
                moveScore++;
            const bool rvalue = IsRvalueReferenceArgument(arg);
            if (pi->IsRvalueRef == rvalue)
                moveScore++;
            if (pi->IsFunctionPointer && !arg.CallerName.empty()
                && HasFunctionWithMoveFlags(arg.CallerName, pi->Rare.get().FuncPtrParams))
            {
                moveScore += 2;  // weight funcptr-IsMove match heavily so it can break a tie
            }
            ++pi;
        }
        return moveScore;
    }

int LLVMBackend::FunctionPointerShapeOf(const LLVMBackend::TypeAndValue& tv, const NamedVariable* nv)
{
        if (tv.IsArrayView || tv.ConstArraySize > 0)
            return 2;
        if (nv != nullptr)
        {
            if (nv->BaseType != nullptr && nv->BaseType->isArrayTy())
                return 2;
            if (auto* slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(nv->Storage))
                if (slot->getAllocatedType()->isArrayTy())
                    return 2;
        }
        return tv.Pointer ? 1 : 0;
    }

std::string LLVMBackend::FuncPtrShapeWord(const TypeAndValue& tv, const NamedVariable* nv) const
{
        // Family, when the source says which one; empty means "say 'closure' and no more".
        std::string family;
        if (tv.TypeName == "__c_fn_ptr") family = "function<>";
        else if (tv.TypeName == "__closure_fat_ptr") family = "Lambda<>";
        else if (IsEncodedClosureType(tv.TypeName))
            family = IsThinEncodedClosureType(tv.TypeName) ? "function<>" : "Lambda<>";
        else if (nv != nullptr && nv->Primary != nullptr && llvm::isa<llvm::Function>(nv->Primary))
            family = "function<>";  // a bare named function is a thin code address

        int shape = FunctionPointerShapeOf(tv, nv);
        if (shape == 2)
        {
            // A fixed 'T[N]' and a 'T[]' view share a shape but are not the same spelling; the
            // length is only known from ConstArraySize, which an alloca-derived shape lacks.
            bool isView = tv.IsArrayView && tv.ConstArraySize == 0;
            if (family.empty()) return isView ? "a closure view" : "a closure array";
            std::string dim = isView ? "[]"
                : (tv.ConstArraySize > 0 ? std::format("[{}]", tv.ConstArraySize) : "[N]");
            return std::format("a '{}{}' {}", family, dim, isView ? "view" : "array");
        }
        if (shape == 1)
            return family.empty() ? "a closure pointer" : std::format("a '{}*' pointer", family);
        return family.empty() ? "a closure value" : std::format("a '{}' value", family);
    }

std::string LLVMBackend::ResolveFuncPtrTypeSpelling(const std::string& typeName) const
{
        std::string cur = typeName;
        for (int hop = 0; hop < 8 && !cur.empty(); hop++)
        {
            std::string aliased = ResolveTypeAlias(cur);
            if (aliased != cur) { cur = aliased; continue; }
            if (auto e = enumBackingTypes.find(cur); e != enumBackingTypes.end()) { cur = e->second; continue; }
            // A namespaced or aliased enum only matches through the scoped walk.
            if (std::string k = ResolveEnumTypeName(cur); !k.empty()) { cur = enumBackingTypes.at(k); continue; }
            break;
        }
        return cur;
    }

std::string LLVMBackend::FuncPtrScalarCanon(const std::string& resolved) const
{
        if (resolved == "void") return "v";
        if (resolved == "bool") return "b";
        LLVMBackend::TypeAndValue probe;
        probe.TypeName = resolved;
        int bits = probe.IsInteger();
        if (bits != -1) return "i" + std::to_string(bits);
        int fbits = probe.IsFloatingPoint();
        if (fbits != -1) return "f" + std::to_string(fbits);
        return "";
    }

std::string LLVMBackend::FuncPtrAbiCanonKey(const std::string& key) const
{
        TypeSpelling spelling;
        if (!DemangleType(*this, key, spelling)) return key;
        std::function<std::string(const TypeSpelling&)> canon =
            [&](const TypeSpelling& value) -> std::string
        {
            if (!value.args.empty())
            {
                std::vector<std::string> args;
                args.reserve(value.args.size());
                for (const auto& arg : value.args)
                    args.push_back(canon(arg));
                return MangleGenericInstance(*this, value.base, args);
            }
            TypeSpelling scalar = value;
            std::string resolved = ResolveFuncPtrTypeSpelling(value.base);
            if (std::string scalarName = FuncPtrScalarCanon(resolved); !scalarName.empty())
                scalar.base = std::move(scalarName);
            return MangleType(*this, scalar);
        };
        return canon(spelling);
}

// EXACT registry hit only. The name handed in is either the declaring-scope key recorded at
// declaration time or an already-resolved spelling, so no scope walk runs here - walking the
// namespace active at COMPARISON time would answer for the wrong scope.
std::string LLVMBackend::FuncPtrStructKey(const std::string& name) const
{
        if (name.empty()) return "";
        std::string resolved = ResolveFuncPtrTypeSpelling(name);
        if (resolved.empty() || HasInterface(resolved)) return "";
        if (dataStructures.count(resolved) == 0) return "";
        return FuncPtrAbiCanonKey(resolved);
    }

std::string LLVMBackend::FuncPtrComponentDeclaringKey(const std::string& name) const
{
        if (name.empty()) return "";
        std::string key = ResolveTypeArgBaseName(name);
        if (key != name) return key;                            // qualified by the scoped walk
        if (name.find('.') != std::string::npos) return name;    // already qualified
        // The walk did not qualify it. It still names the GLOBAL type when one is registered
        // under exactly that key - global scope is the last rung of the very same walk.
        return dataStructures.count(name) != 0 ? name : "";
    }

LLVMBackend::FuncPtrComponent LLVMBackend::FuncPtrComponentOf(const std::string& typeName, bool pointer,
        int pointerDepth, const std::string& resolvedKey, bool isArrayView, int64_t constMask, bool isAlias) const
{
        FuncPtrComponent c;
        c.IsAlias = isAlias;
        c.IsArrayView = isArrayView;
        c.ConstMask = constMask;
        c.PointerDepth = pointer ? pointerDepth : 0;
        std::string resolved = ResolveFuncPtrTypeSpelling(typeName);
        if (resolved.empty()) return c;
        // `string` normalizes to char*, a single level - it cannot carry a written '*' count.
        if (resolved == "string" && !isArrayView)
        {
            resolved = "char";
            pointer = true;
            c.PointerDepth = 1;
        }

        const TypeAndValue* functionType = GetEncodedClosureType(resolved);
        if (functionType == nullptr)
            functionType = FindFunctionTypeAlias(resolved);
        if (functionType != nullptr)
        {
            std::vector<FuncPtrComponent> components;
            if (FuncPtrSignatureOf(*functionType, components))
            {
                c.Known = true;
                c.IsFunctionType = true;
                c.FunctionIsThin = functionType->IsThinFnPtr();
                c.FunctionVariadic = functionType->FuncPtrVariadic;
                c.FunctionComponents = std::move(components);
                c.Canon = pointer ? "p:f" : "f";
                return c;
            }
        }

        std::string scalar = FuncPtrScalarCanon(resolved);
        if (!pointer)
        {
            if (!scalar.empty()) { c.Known = true; c.Canon = scalar; return c; }
        }
        else
        {
            if (!scalar.empty())
                c.ScalarPointeeClass = resolved == "long" || resolved == "ulong"
                    ? "long" : scalar;
            if (scalar == "v") { c.Known = true; c.Canon = "p:v"; return c; }
            if (!scalar.empty()) { c.Known = true; c.Canon = "p:" + scalar; return c; }
        }
        // The runtime fat-closure placeholder carries no call signature, so it is not proof of a mismatch.
        if (resolved == "__closure_fat_ptr") return c;
        // The declaring-scope key recorded where the spelling still had a scope; with none recorded
        // the spelling is tried as an exact key (FuncPtrSigOfSymbol, already fully scoped).
        std::string key = FuncPtrStructKey(resolvedKey);
        if (key.empty()) key = FuncPtrStructKey(resolved);
        if (!key.empty())
        {
            c.Known = true;
            c.Canon = pointer ? "p:s" : "s";
            c.StructKey = std::move(key);
        }
        return c;
    }

LLVMBackend::FuncPtrComponent LLVMBackend::FuncPtrFunctionTypeComponentOf(const TypeAndValue& signature,
        bool pointer, int pointerDepth, bool isArrayView, int64_t constMask, bool isAlias) const
{
        FuncPtrComponent c;
        c.IsAlias = isAlias;
        c.IsArrayView = isArrayView;
        c.ConstMask = constMask;
        c.PointerDepth = pointer ? pointerDepth : 0;
        std::vector<FuncPtrComponent> components;
        if (!FuncPtrSignatureOf(signature, components)) return c;
        c.Known = true;
        c.IsFunctionType = true;
        c.FunctionIsThin = signature.IsThinFnPtr();
        c.FunctionVariadic = signature.FuncPtrVariadic;
        c.FunctionComponents = std::move(components);
        c.Canon = pointer ? "p:f" : "f";
        return c;
    }

LLVMBackend::FuncPtrComponent LLVMBackend::FuncPtrComponentOf(const TypeAndValue::FuncPtrParam& param) const
{
        if (param.FunctionTypeSignature)
            return FuncPtrFunctionTypeComponentOf(*param.FunctionTypeSignature, param.Pointer,
                param.PointerDepth, param.IsArrayView, param.ConstMask, param.IsAlias);
        return FuncPtrComponentOf(param.TypeName, param.Pointer, param.PointerDepth,
            param.ResolvedTypeKey, param.IsArrayView, param.ConstMask, param.IsAlias);
    }

bool LLVMBackend::ComponentsProvablyDiffer(const FuncPtrComponent& a, const FuncPtrComponent& b)
{
        if (a.IsAlias != b.IsAlias) return true;
        if (!a.Known || !b.Known) return false;
        if (a.IsArrayView != b.IsArrayView) return true;
        if ((a.IsArrayView || b.IsArrayView)
            && a.ConstMask >= 0 && b.ConstMask >= 0 && a.ConstMask != b.ConstMask)
            return true;
        if (a.Canon != b.Canon) return true;
        if (a.Canon.starts_with("p:") && b.Canon.starts_with("p:")
            && !a.ScalarPointeeClass.empty() && !b.ScalarPointeeClass.empty()
            && a.ScalarPointeeClass != b.ScalarPointeeClass)
            return true;
        if (a.IsFunctionType != b.IsFunctionType) return true;
        if (a.IsFunctionType)
        {
            if (a.FunctionIsThin != b.FunctionIsThin
                || a.FunctionVariadic != b.FunctionVariadic
                || a.FunctionComponents.size() != b.FunctionComponents.size())
                return true;
            for (size_t i = 0; i < a.FunctionComponents.size(); i++)
                if (ComponentsProvablyDiffer(a.FunctionComponents[i], b.FunctionComponents[i]))
                    return true;
        }
        // Same pointee, different number of '*'. Canon collapses every depth onto one "p:" token,
        // so this is the only place `int*` and `int**` are told apart - and an unrecorded depth (0)
        // on either side proves nothing, exactly like an unresolvable Canon.
        if (a.PointerDepth > 0 && b.PointerDepth > 0 && a.PointerDepth != b.PointerDepth)
            return true;
        // Two struct components at the same shape. Both sides resolved to exactly one declaring
        // key, so different keys are different types; an unresolved side proves nothing above.
        if (!a.StructKey.empty() && !b.StructKey.empty())
            return a.StructKey != b.StructKey;
        return false;
    }

bool LLVMBackend::FuncPtrSignatureOf(const LLVMBackend::TypeAndValue& tv, std::vector<FuncPtrComponent>& out) const
{
        const TypeAndValue* selected = &tv;
        if (tv.Rare.get().FuncPtrReturnTypeName.empty() && !tv.Pointer)
            if (const auto* encoded = GetEncodedClosureType(tv.TypeName))
                selected = encoded;
        const TypeAndValue& signature = *selected;
        if (signature.Rare.get().FuncPtrReturnTypeName.empty()) return false;
        out.clear();
        if (signature.Rare.get().FuncPtrReturnFunctionType)
            out.push_back(FuncPtrFunctionTypeComponentOf(*signature.Rare.get().FuncPtrReturnFunctionType,
                signature.FuncPtrReturnPointer, signature.FuncPtrReturnPointerDepth,
                false, signature.FuncPtrReturnConstMask, signature.FuncPtrReturnAlias));
        else
            out.push_back(FuncPtrComponentOf(signature.Rare.get().FuncPtrReturnTypeName, signature.FuncPtrReturnPointer,
                signature.FuncPtrReturnPointerDepth, signature.Rare.get().FuncPtrReturnResolvedKey,
                false, signature.FuncPtrReturnConstMask, signature.FuncPtrReturnAlias));
        for (const auto& p : signature.Rare.get().FuncPtrParams)
            out.push_back(FuncPtrComponentOf(p));
        return true;
    }

static bool IsUnknownFatClosureSignature(const LLVMBackend::TypeAndValue& tv)
{
        return !tv.Pointer && tv.Rare.get().FuncPtrReturnTypeName.empty()
            && ((tv.IsFunctionPointer && !tv.IsThinFnPtr())
                || tv.TypeName == "__closure_fat_ptr");
}

bool LLVMBackend::FuncPtrSignaturesProvablyDiffer(const LLVMBackend::TypeAndValue& a,
        const LLVMBackend::TypeAndValue& b) const
{
        const TypeAndValue* leftSelected = &a;
        const TypeAndValue* rightSelected = &b;
        if (a.Rare.get().FuncPtrReturnTypeName.empty() && !a.Pointer)
            if (const auto* encoded = GetEncodedClosureType(a.TypeName))
                leftSelected = encoded;
        if (b.Rare.get().FuncPtrReturnTypeName.empty() && !b.Pointer)
            if (const auto* encoded = GetEncodedClosureType(b.TypeName))
                rightSelected = encoded;
        const TypeAndValue& left = *leftSelected;
        const TypeAndValue& right = *rightSelected;
        std::vector<FuncPtrComponent> sa, sb;
        if (!FuncPtrSignatureOf(left, sa))
            return IsUnknownFatClosureSignature(left)
                && FuncPtrSignatureOf(right, sb)
                && right.IsFunctionPointer && !right.IsThinFnPtr();
        if (!FuncPtrSignatureOf(right, sb))
            return false;
        // C: `int(*)(int, ...)` and `int(*)(int)` are different types, whatever the fixed parts.
        if (left.FuncPtrVariadic != right.FuncPtrVariadic)
            return true;
        if (sa.size() != sb.size())
            return true;
        for (size_t i = 0; i < sa.size(); i++)
            if (ComponentsProvablyDiffer(sa[i], sb[i]))
                return true;
        return false;
    }

LLVMBackend::TypeAndValue LLVMBackend::FuncPtrSigOfSymbol(const FunctionSymbol& sym) const
{
        TypeAndValue sig;
        sig.IsFunctionPointer = true;
        sig.TypeName = "__c_fn_ptr";
        if (!sym.ReturnType.TypeName.empty() || sig.Rare.engaged())
            sig.Rare.mut().FuncPtrReturnTypeName = sym.ReturnType.TypeName;
        if (sym.ReturnType.IsFunctionPointer && !sym.ReturnType.Rare.get().FuncPtrReturnTypeName.empty())
            sig.Rare.mut().FuncPtrReturnFunctionType = std::make_shared<TypeAndValue>(sym.ReturnType);
        sig.FuncPtrReturnPointer = sym.ReturnType.Pointer;
        sig.FuncPtrReturnOwned = sym.ReturnType.IsMove;
        sig.FuncPtrReturnAlias = sym.ReturnType.IsAlias;
        sig.FuncPtrVariadic = sym.Variadic;
        sig.FuncPtrReturnPointerDepth = sym.ReturnType.ValuePointerDepth();
        // Pointee const is part of the function type, a C++ function's included.
        sig.FuncPtrReturnConstMask = sym.ReturnType.FunctionReturnConstMask();
        // A C++ reference result keeps its reference level: binding checks tell its const from a native alias's.
        sig.CxxRefLevel = sym.ReturnType.CxxRefLevel;
        for (const auto& p : sym.Parameters)
        {
            TypeAndValue::FuncPtrParam fp;
            fp.TypeName = p.TypeName;
            if (p.IsFunctionPointer && !p.Rare.get().FuncPtrReturnTypeName.empty())
                fp.FunctionTypeSignature = std::make_shared<TypeAndValue>(p);
            fp.Pointer = p.Pointer;
            fp.IsArrayView = p.IsArrayView;
            fp.AllocAlignValue = p.AllocAlignValue;
            fp.IsMove = p.IsMove;
            // The function's INFERRED owning sinks are part of what a funcptr bound to it must
            // honour at the indirect call; a declared spelling cannot restate them.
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
            // Same predicate the callee lowers by: an alias closure/fn-ptr param is passed by address.
            fp.IsAlias = ParameterIsAliasByPointer(p);
            fp.IsPointeeConst = (fp.ConstMask & 1) != 0;
            if (sym.IsCxx) fp.SetCxxReferentFromParameter(p);
            sig.Rare.mut().FuncPtrParams.push_back(fp);
        }
        return sig;
    }

LLVMBackend::TypeAndValue LLVMBackend::FuncPtrSigOfBoundFunction(const std::string& functionName,
        const llvm::Function* fn) const
{
        if (fn == nullptr) return {};
        auto it = functionTable.find(ResolveQualifiedName(functionName));
        if (it == functionTable.end()) return {};
        for (const auto& sym : it->second)
            if (sym.Function == fn) return FuncPtrSigOfSymbol(sym);
        return {};
    }

bool LLVMBackend::HasOverloadSetForFunction(const llvm::Function* fn) const
{
        std::string name;
        const FunctionSymbol* resolved = FindSymbolForFunction(fn, &name);
        if (resolved == nullptr || resolved->IsMethod) return false;
        auto entry = functionTable.find(name);
        if (entry == functionTable.end()) return false;
        const auto& overloads = entry->second;
        if (gts.genericFunctionTemplates.contains(name)
            && (gts.coreGenericTemplates.count(name) == 0
                || IsExplicitCoreFunction(name, true)))
            return true;
        std::vector<const FunctionSymbol*> distinct;
        for (const auto& sym : overloads)
        {
            if (sym.IsMethod) continue;
            const bool duplicate = std::any_of(distinct.begin(), distinct.end(), [&](const auto* prior) {
                return (sym.Function != nullptr && sym.Function == prior->Function)
                    || (sym.Function == nullptr && prior->Function == nullptr
                        && sym.UniqueName == prior->UniqueName);
            });
            if (!duplicate && distinct.size() < 2) distinct.push_back(&sym);
            if (distinct.size() > 1) return true;
        }
        return false;
    }

bool LLVMBackend::NamedFunctionProvablyMismatchesFuncPtr(const std::string& functionName,
        const TypeAndValue& param) const
{
        auto it = functionTable.find(functionName);
        if (it == functionTable.end() || it->second.empty()) return false;
        for (const auto& sym : it->second)
        {
            const auto sig = FuncPtrSigOfSymbol(sym);
            if (!FuncPtrSignaturesProvablyDiffer(AliasAlignedCallbackSig(sig, param), param)
                || FuncPtrFewerParamsCanAdapt(sig, param))
                return false;
        }
        return true;
    }

const LLVMBackend::FunctionSymbol* LLVMBackend::NamedFunctionOverloadForFuncPtr(
        const std::string& functionName, const TypeAndValue& param) const
{
        auto it = functionTable.find(ResolveQualifiedName(functionName));
        if (it == functionTable.end()) return nullptr;
        for (const auto& sym : it->second)
        {
            const auto sig = FuncPtrSigOfSymbol(sym);
            if (!sym.IsMethod && (!FuncPtrSignaturesProvablyDiffer(AliasAlignedCallbackSig(sig, param), param)
                || FuncPtrFewerParamsCanAdapt(sig, param)))
                return &sym;
        }
        return nullptr;
    }

bool LLVMBackend::IsNamedFunctionValue(const NamedVariable& arg) const
{
        return arg.GenericFunctionValue || (arg.Primary != nullptr
            && llvm::isa<llvm::Function>(arg.Primary->stripPointerCasts()));
}

bool LLVMBackend::NamedFunctionArgMismatches(const NamedVariable& arg, const TypeAndValue& param) const
{
        if (!param.IsFunctionPointer || arg.CallerName.empty() || !IsNamedFunctionValue(arg)) return false;
        if (!arg.TypeAndValue.Rare.get().FuncPtrReturnTypeName.empty()) return false;
        return NamedFunctionProvablyMismatchesFuncPtr(arg.CallerName, param);
    }

std::string LLVMBackend::FuncPtrAliasParamSpelling(const TypeAndValue::FuncPtrParam& p) const
{
        return FuncPtrAliasComponentSpelling(p.AliasSpelling);
}

std::string LLVMBackend::FuncPtrAliasComponentSpelling(const std::string& spelling) const
{
        // The alias name already carries its own levels and const, so only the written stars
        // print here; reapplying the mask would put the alias's pointee const on the wrong level.
        std::string name = spelling;
        int written = 0;
        while (!name.empty() && name.back() == '*') { name.pop_back(); ++written; }
        TypeAndValue type;
        type.TypeName = name;
        type.PointerDepth = written;
        type.Pointer = written > 0;
        return SpellType(*this, type);
}

std::string LLVMBackend::FuncPtrSpellingOf(const LLVMBackend::TypeAndValue& tv, bool showParamMove) const
{
        TypeAndValue signature = tv;
        if (signature.Rare.get().FuncPtrReturnTypeName.empty() && !signature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(signature.TypeName))
                signature = *encoded;
        const std::string familyName = signature.IsThinFnPtr() ? "function<" : "Lambda<";
        if (signature.Rare.get().DiagnosticTypeName.starts_with(familyName)
            && signature.Rare.get().DiagnosticTypeName.ends_with(">"))
        {
            std::string spelling = signature.Rare.get().DiagnosticTypeName.substr(familyName.size(),
                signature.Rare.get().DiagnosticTypeName.size() - familyName.size() - 1);
            if (signature.FuncPtrReturnOwned && !spelling.starts_with("move "))
                spelling = "move " + spelling;
            return spelling;
        }
        // One '*' per recorded level, so a depth mismatch is visible as `int**` vs `int*` rather
        // than as two identical-looking spellings; recorded pointee const prints whole-word.
        auto component = [&](const std::string& name, bool pointer, int depth,
                             int64_t constMask, bool isArrayView) {
            TypeAndValue type;
            type.TypeName = name;
            type.Pointer = pointer || isArrayView;
            type.IsArrayView = isArrayView;
            type.PointerDepth = depth;
            type.ElemPointer = type.Pointer && depth >= 2;
            if (constMask >= 0) type.ConstMask = static_cast<uint32_t>(constMask);
            if ((pointer || isArrayView) && constMask > 0)
            {
                type.PointerDepth = std::max(depth, 1);
                type.ElemPointer = type.PointerDepth >= 2;
                return SpellTypeForSymbolDump(*this, type);
            }
            return SpellType(*this, type);
        };
        auto nestedFunctionType = [&](const TypeAndValue& nested) {
            return std::string(nested.IsThinFnPtr() ? "function<" : "Lambda<")
                + FuncPtrSpellingOf(nested) + ">";
        };
        std::string returnSpelling = !signature.Rare.get().FuncPtrReturnAliasSpelling.empty()
            ? FuncPtrAliasComponentSpelling(signature.Rare.get().FuncPtrReturnAliasSpelling)
            : signature.Rare.get().FuncPtrReturnFunctionType && !signature.FuncPtrReturnPointer
                ? nestedFunctionType(*signature.Rare.get().FuncPtrReturnFunctionType)
                : component(signature.Rare.get().FuncPtrReturnTypeName,
                signature.FuncPtrReturnPointer, signature.FuncPtrReturnPointerDepth,
                signature.FuncPtrReturnConstMask, false);
        if (signature.FuncPtrReturnOwned) returnSpelling = "move " + returnSpelling;
        std::string s = returnSpelling + "(";
        for (size_t i = 0; i < signature.Rare.get().FuncPtrParams.size(); i++)
        {
            if (i > 0) s += ", ";
            const auto& p = signature.Rare.get().FuncPtrParams[i];
            if (showParamMove && p.IsMove) s += "move ";
            if (!p.AliasSpelling.empty())
                s += FuncPtrAliasParamSpelling(p);
            else if (p.FunctionTypeSignature && !p.Pointer)
                s += nestedFunctionType(*p.FunctionTypeSignature);
            else
                s += component(p.TypeName, p.Pointer, p.PointerDepth, p.ConstMask, p.IsArrayView);
        }
        if (signature.FuncPtrVariadic) s += signature.Rare.get().FuncPtrParams.empty() ? "..." : ", ...";
        return s + ")";
    }

// A native value alias result's const is not compared (adding const binds; master accepts dropping it).
// A C++ reference result refuses only a const referent bound to a mutable alias slot.
bool LLVMBackend::FuncPtrPointeeConstDiffers(const TypeAndValue& value, const TypeAndValue& slot,
        std::string& valueSpelled, std::string& slotSpelled) const
{
        const TypeAndValue* source = &value;
        const TypeAndValue* target = &slot;
        if (source->Rare.get().FuncPtrReturnTypeName.empty() && !source->Pointer)
            if (const auto* encoded = GetEncodedClosureType(source->TypeName))
                source = encoded;
        if (target->Rare.get().FuncPtrReturnTypeName.empty() && !target->Pointer)
            if (const auto* encoded = GetEncodedClosureType(target->TypeName))
                target = encoded;
        if (source->Rare.get().FuncPtrReturnTypeName.empty() || target->Rare.get().FuncPtrReturnTypeName.empty()
            || !target->IsFunctionPointer)
            return false;
        auto differ = [](int a, int b) { return a >= 0 && b >= 0 && a != b; };
        const bool nativeValueAlias = source->FuncPtrReturnAlias && !source->IsCxxRef() && !source->FuncPtrReturnPointer;
        bool differs = false;
        if (!nativeValueAlias && source->IsCxxRef() && target->FuncPtrReturnAlias)
            differs = source->FuncPtrReturnConstMask >= 0 && target->FuncPtrReturnConstMask >= 0
                && (source->FuncPtrReturnConstMask & ~target->FuncPtrReturnConstMask) != 0;
        else if (!nativeValueAlias)
            differs = differ(source->FuncPtrReturnConstMask, target->FuncPtrReturnConstMask);
        // The shared prefix: an arity difference is the bind rule's business.
        for (size_t i = 0; i < source->Rare.get().FuncPtrParams.size() && i < target->Rare.get().FuncPtrParams.size(); i++)
            differs = differs || differ(source->Rare.get().FuncPtrParams[i].ConstMask, target->Rare.get().FuncPtrParams[i].ConstMask);
        if (!differs) return false;
        auto family = [](const TypeAndValue& t) {
            return std::string(t.IsFunctionPointer && !t.IsThinFnPtr() ? "Lambda" : "function");
        };
        valueSpelled = family(*source) + "<" + FuncPtrSpellingOf(*source) + ">";
        slotSpelled = family(*target) + "<" + FuncPtrSpellingOf(*target) + ">";
        return true;
    }

const LLVMBackend::TypeAndValue& LLVMBackend::FuncPtrValueSignatureRef(const NamedVariable& value,
                                                                        std::optional<TypeAndValue>& storage) const
{
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value.Primary))
            if (const auto* symbol = FindSymbolForFunction(fn)) {
                storage.emplace(FuncPtrSigOfSymbol(*symbol));
                return *storage;
            }
        return value.TypeAndValue;
}

std::string LLVMBackend::DescribeFuncPtrConstMismatch(const TypeAndValue& slot, const NamedVariable& value,
        FuncPtrConstRole role) const
{
        std::string from, to;
        std::optional<TypeAndValue> signatureStorage;
        if (!FuncPtrPointeeConstDiffers(FuncPtrValueSignatureRef(value, signatureStorage), slot, from, to)) return "";
        if (role == FuncPtrConstRole::Return)
            return std::format("cannot return '{}' as '{}': the conversion discards const", from, to);
        return std::format("cannot convert '{}' to '{}': the conversion discards const. "
            "Use an explicit cast if the object is really writable", from, to);
    }

// Variadic-ness is a signature fact: C never converts between `R(*)(P, ...)` and `R(*)(P)`.
static std::string VariadicMismatchReason(bool slotVariadic)
{
        return slotVariadic
            ? "the slot takes a variadic '...' tail and the function does not"
            : "the function takes a variadic '...' tail and the slot does not";
}

std::string LLVMBackend::FuncPtrDifferenceOf(const std::vector<FuncPtrComponent>& sa,
        const std::vector<FuncPtrComponent>& sb) const
{
        if (sa.size() != sb.size())
            return std::format("arity differs: one takes {} parameter(s), the other {}",
                sa.size() - 1, sb.size() - 1);
        for (size_t i = 0; i < sa.size(); i++)
            if (ComponentsProvablyDiffer(sa[i], sb[i]))
                return (i == 0) ? "the return type differs" : std::format("parameter {} differs", i);
        return "";
    }

std::string LLVMBackend::DescribeFuncPtrSignatureMismatch(const LLVMBackend::TypeAndValue& arg,
        const LLVMBackend::TypeAndValue& param) const
{
        TypeAndValue argument = arg, parameter = param;
        if (argument.Rare.get().FuncPtrReturnTypeName.empty() && !argument.Pointer)
            if (const auto* encoded = GetEncodedClosureType(argument.TypeName))
                argument = *encoded;
        if (parameter.Rare.get().FuncPtrReturnTypeName.empty() && !parameter.Pointer)
            if (const auto* encoded = GetEncodedClosureType(parameter.TypeName))
                parameter = *encoded;
        std::vector<FuncPtrComponent> sa, sb;
        const bool hasArgumentSignature = FuncPtrSignatureOf(argument, sa);
        const bool hasParameterSignature = FuncPtrSignatureOf(parameter, sb);
        if (!hasArgumentSignature || !hasParameterSignature)
        {
            if (IsUnknownFatClosureSignature(argument) && hasParameterSignature
                && parameter.IsFunctionPointer && !parameter.IsThinFnPtr())
                return std::format("function-pointer signature mismatch: parameter takes '{}' but the "
                    "fat closure's signature is unknown", FuncPtrSpellingOf(parameter));
            return "";
        }
        std::string why = argument.FuncPtrVariadic != parameter.FuncPtrVariadic
            ? VariadicMismatchReason(parameter.FuncPtrVariadic)
            : FuncPtrDifferenceOf(sa, sb);
        if (why.empty()) return "";
        return std::format(
            "function-pointer signature mismatch: parameter takes '{}' but the argument is "
            "'{}' - {}", FuncPtrSpellingOf(parameter), FuncPtrSpellingOf(argument), why);
    }

std::string LLVMBackend::DescribeFuncPtrVariadicMismatch(const LLVMBackend::TypeAndValue& slot,
        const LLVMBackend::TypeAndValue& value) const
{
        TypeAndValue slotSignature = slot, valueSignature = value;
        if (slotSignature.Rare.get().FuncPtrReturnTypeName.empty() && !slotSignature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(slotSignature.TypeName))
                slotSignature = *encoded;
        if (valueSignature.Rare.get().FuncPtrReturnTypeName.empty() && !valueSignature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(valueSignature.TypeName))
                valueSignature = *encoded;
        std::vector<FuncPtrComponent> ss, sv;
        if (!FuncPtrSignatureOf(slotSignature, ss) || !FuncPtrSignatureOf(valueSignature, sv))
            return "";
        if (slotSignature.FuncPtrVariadic == valueSignature.FuncPtrVariadic)
            return "";
        return std::format(
            "function-pointer signature mismatch: slot takes '{}' but the value is '{}' - {}",
            FuncPtrSpellingOf(slotSignature), FuncPtrSpellingOf(valueSignature),
            VariadicMismatchReason(slotSignature.FuncPtrVariadic));
    }

// The bind rule itself, shared by named functions and lambda literals. Empty when fn can bind dest.
std::string LLVMBackend::FuncPtrBindReason(const LLVMBackend::TypeAndValue& fn,
        const LLVMBackend::TypeAndValue& dest, bool compareReturnOwnership) const
{
        TypeAndValue function = fn, destination = dest;
        if (function.Rare.get().FuncPtrReturnTypeName.empty() && !function.Pointer)
            if (const auto* encoded = GetEncodedClosureType(function.TypeName))
                function = *encoded;
        if (destination.Rare.get().FuncPtrReturnTypeName.empty() && !destination.Pointer)
            if (const auto* encoded = GetEncodedClosureType(destination.TypeName))
                destination = *encoded;
        std::vector<FuncPtrComponent> sa, sb;
        if (!FuncPtrSignatureOf(function, sa) || !FuncPtrSignatureOf(destination, sb))
            return "";
        std::string why;
        if (function.FuncPtrVariadic != destination.FuncPtrVariadic)
            why = VariadicMismatchReason(destination.FuncPtrVariadic);
        else if (sa.size() > sb.size())
            why = std::format("it takes {} parameter(s) but the slot supplies only {}",
                sa.size() - 1, sb.size() - 1);
        for (size_t i = 0; i < sa.size() && why.empty(); i++)
            if (sa[i].IsAlias != sb[i].IsAlias)
                why = (i == 0) ? "the return is 'alias' in one signature and by value in the other"
                    : std::format("parameter {} is 'alias' in one signature and by value in the other", i);
            else if (ComponentsProvablyDiffer(sa[i], sb[i]))
                why = (i == 0) ? "the return type differs" : std::format("parameter {} differs", i);
        if (why.empty() && compareReturnOwnership
            && function.FuncPtrReturnPointer && destination.FuncPtrReturnPointer
            && function.FuncPtrReturnOwned != destination.FuncPtrReturnOwned)
            why = function.FuncPtrReturnOwned
                ? "it returns an owning 'move' pointer but the slot's return is borrowed (declare the "
                  "slot's return 'move')"
                : "it returns a borrowed pointer but the slot's return is owning ('move'); remove "
                  "'move' from the slot's return";
        return why;
    }

// The signature a callable argument carries: a named function's own, else the value's closure type.
bool LLVMBackend::CallableArgumentSignature(const LLVMBackend::NamedVariable& value,
        LLVMBackend::TypeAndValue& signature) const
{
        signature = value.TypeAndValue;
        // A lambda literal is a Function with no symbol: its value's type carries the signature.
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value.Primary))
            if (const auto* symbol = FindSymbolForFunction(fn))
            {
                // An overload set resolves against the slot later; it has no return ownership yet.
                auto overloads = functionTable.find(value.CallerName.get());
                if (overloads != functionTable.end() && overloads->second.size() > 1) return false;
                signature = FuncPtrSigOfSymbol(*symbol);
                return true;
            }
        if (signature.Rare.get().FuncPtrReturnTypeName.empty() && !signature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(signature.TypeName))
                signature = *encoded;
        return signature.IsFunctionPointer || !signature.Rare.get().FuncPtrReturnTypeName.empty();
}

bool LLVMBackend::FuncPtrReturnOwnershipDiffers(const LLVMBackend::NamedVariable& value,
        const LLVMBackend::TypeAndValue& slot) const
{
        TypeAndValue source, destination = slot;
        if (destination.Rare.get().FuncPtrReturnTypeName.empty() && !destination.Pointer)
            if (const auto* encoded = GetEncodedClosureType(destination.TypeName))
                destination = *encoded;
        if (!destination.IsFunctionPointer || !CallableArgumentSignature(value, source))
            return false;
        return source.FuncPtrReturnAlias != destination.FuncPtrReturnAlias
            || (source.FuncPtrReturnPointer && destination.FuncPtrReturnPointer
                && source.FuncPtrReturnOwned != destination.FuncPtrReturnOwned);
}

bool LLVMBackend::IsThinFunctionValue(const LLVMBackend::NamedVariable& value) const
{
        const TypeAndValue& declared = value.HasOriginalArgumentType
            ? value.OriginalArgumentType.get() : value.TypeAndValue;
        if (declared.Pointer || (value.Primary != nullptr && llvm::isa<llvm::Function>(value.Primary)))
            return false;
        const auto* encoded = GetEncodedClosureType(declared.TypeName);
        return declared.IsThinFnPtr() || (encoded != nullptr && encoded->IsThinFnPtr());
}

bool LLVMBackend::IsOwningFunctionValueToClosure(const LLVMBackend::NamedVariable& value,
        const LLVMBackend::TypeAndValue& slot) const
{
        TypeAndValue source, destination = slot;
        if (destination.Rare.get().FuncPtrReturnTypeName.empty() && !destination.Pointer)
            if (const auto* encoded = GetEncodedClosureType(destination.TypeName))
                destination = *encoded;
        return IsThinFunctionValue(value) && CallableArgumentSignature(value, source)
            && destination.IsFunctionPointer && !destination.IsThinFnPtr()
            && source.FuncPtrReturnOwned && destination.FuncPtrReturnPointer && destination.FuncPtrReturnOwned;
}

bool LLVMBackend::FuncPtrReturnsOwnedPointer(const LLVMBackend::NamedVariable& value) const
{
        TypeAndValue source;
        return CallableArgumentSignature(value, source)
            && source.FuncPtrReturnPointer && source.FuncPtrReturnOwned;
}

// T287: the ownership half of the bind rule, for a function-pointer VALUE. A named function gets
// the same two facts from FuncPtrBindReason; a lambda literal or variable carries them on its type.
std::string LLVMBackend::FuncPtrValueOwnershipReason(const LLVMBackend::TypeAndValue& source,
        const LLVMBackend::TypeAndValue& slot, bool compareReturnOwnership)
{
        TypeAndValue src = source, dst = slot;
        if (src.Rare.get().FuncPtrReturnTypeName.empty() && !src.Pointer)
            if (const auto* encoded = GetEncodedClosureType(src.TypeName))
                src = *encoded;
        if (dst.Rare.get().FuncPtrReturnTypeName.empty() && !dst.Pointer)
            if (const auto* encoded = GetEncodedClosureType(dst.TypeName))
                dst = *encoded;
        if (!dst.IsFunctionPointer) return "";
        if (compareReturnOwnership && src.FuncPtrReturnPointer && dst.FuncPtrReturnPointer
            && src.FuncPtrReturnOwned != dst.FuncPtrReturnOwned)
            return src.FuncPtrReturnOwned
                ? "it returns an owning 'move' pointer but the slot's return is borrowed (declare the "
                  "slot's return 'move')"
                : "it returns a borrowed pointer but the slot's return is owning ('move'); remove "
                  "'move' from the slot's return";
        // Different arities are the adaptation rule's business (FuncPtrFewerParamsCanAdapt), not 'move'.
        if (src.Rare.get().FuncPtrParams.size() != dst.Rare.get().FuncPtrParams.size()) return "";
        for (size_t i = 0; i < dst.Rare.get().FuncPtrParams.size(); i++)
            if (!FuncPtrParamMoveAgrees(dst.Rare.get().FuncPtrParams[i], src.Rare.get().FuncPtrParams[i]))
                return std::format("parameter {} differs in 'move' modifier - 'move' is part of the "
                    "function-pointer type", i + 1);
        return "";
    }

std::string LLVMBackend::FuncPtrValueOwnershipReason(const LLVMBackend::NamedVariable& value,
        const LLVMBackend::TypeAndValue& slot, bool compareReturnOwnership)
{
        TypeAndValue source = value.TypeAndValue;
        const FunctionSymbol* symbol = nullptr;
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value.Primary))
            if ((symbol = FindSymbolForFunction(fn)))
                source = FuncPtrSigOfSymbol(*symbol);
        std::string reason = FuncPtrValueOwnershipReason(source, slot, compareReturnOwnership);
        // Primary is the first-declared overload; one that binds the slot exactly (same arity, types
        // and 'move' modifiers) clears the name, since that is the overload the slot resolves to.
        TypeAndValue dst = slot;
        if (dst.Rare.get().FuncPtrReturnTypeName.empty() && !dst.Pointer)
            if (const auto* encoded = GetEncodedClosureType(dst.TypeName))
                dst = *encoded;
        // Identity, not the move-only compatibility check: only an exact signature resolves here.
        auto bindsExactly = [&](const TypeAndValue& sig) {
            std::vector<FuncPtrComponent> sa, sb;
            if (sig.Rare.get().FuncPtrParams.size() != dst.Rare.get().FuncPtrParams.size() || sig.FuncPtrVariadic != dst.FuncPtrVariadic
                || !FuncPtrSignatureOf(sig, sa) || !FuncPtrSignatureOf(dst, sb) || sa.size() != sb.size())
                return false;
            for (size_t i = 0; i < sa.size(); i++)
                if (!sa[i].Known || !sb[i].Known || sa[i].IsArrayView != sb[i].IsArrayView
                    || sa[i].Canon != sb[i].Canon
                    || sa[i].ScalarPointeeClass != sb[i].ScalarPointeeClass
                    || sa[i].StructKey != sb[i].StructKey || sa[i].PointerDepth != sb[i].PointerDepth)
                    return false;
            return FuncPtrValueOwnershipReason(sig, slot, compareReturnOwnership).empty();
        };
        if (!reason.empty() && symbol != nullptr)
            if (auto it = functionTable.find(symbol->SourceName); it != functionTable.end())
                for (const auto& overload : it->second)
                    if (!overload.IsMethod && bindsExactly(FuncPtrSigOfSymbol(overload)))
                        return "";
        return reason;
    }

bool LLVMBackend::FuncPtrFewerParamsCanAdapt(const TypeAndValue& source,
        const TypeAndValue& slot) const
{
        TypeAndValue sourceSig = source;
        TypeAndValue slotSig = slot;
        if (!sourceSig.IsFunctionPointer && !sourceSig.Pointer)
            if (const auto* enc = GetEncodedClosureType(sourceSig.TypeName))
                sourceSig = *enc;
        if (!slotSig.IsFunctionPointer && !slotSig.Pointer)
            if (const auto* enc = GetEncodedClosureType(slotSig.TypeName))
                slotSig = *enc;
        if (!slotSig.IsFunctionPointer || slotSig.IsThinFnPtr()
            || sourceSig.Rare.get().FuncPtrParams.size() >= slotSig.Rare.get().FuncPtrParams.size()
            || sourceSig.FuncPtrVariadic || slotSig.FuncPtrVariadic
            || !FuncPtrBindReason(sourceSig, slotSig, true).empty())
            return false;
        for (size_t i = 0; i < sourceSig.Rare.get().FuncPtrParams.size(); ++i)
        {
            const auto& src = sourceSig.Rare.get().FuncPtrParams[i];
            const auto& dst = slotSig.Rare.get().FuncPtrParams[i];
            if ((src.AllocAlignValue != 0 && dst.AllocAlignValue != 0
                    && src.AllocAlignValue != dst.AllocAlignValue)
                || src.IsMove != dst.IsMove)
                return false;
        }
        return true;
    }

LLVMBackend::TypeAndValue LLVMBackend::AliasAlignedCallbackSig(const TypeAndValue& fn,
        const TypeAndValue& dest) const
{
        TypeAndValue aligned = fn;
        if (aligned.Rare.get().FuncPtrParams.size() == dest.Rare.get().FuncPtrParams.size())
            for (size_t i = 0; i < aligned.Rare.get().FuncPtrParams.size(); i++)
            {
                if (aligned.Rare.get().FuncPtrParams[i].IsAlias && !dest.Rare.get().FuncPtrParams[i].IsAlias)
                    aligned.Rare.mut().FuncPtrParams[i].IsAlias = false;
                else if (!aligned.Rare.get().FuncPtrParams[i].IsAlias && dest.Rare.get().FuncPtrParams[i].IsAlias
                    && CxxClassRefCallbackPointerShapeMatches(
                        aligned.Rare.get().FuncPtrParams[i], dest.Rare.get().FuncPtrParams[i]))
                    aligned.Rare.mut().FuncPtrParams[i].IsAlias = true;
            }
        return aligned;
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::CxxClassRefCallbackPointerShapeMatches(
        const TypeAndValue::FuncPtrParam& fn, const TypeAndValue::FuncPtrParam& dest) const
{
        auto isSingleClassPointer = [&](const TypeAndValue::FuncPtrParam& param) {
            return param.Pointer && !param.IsArrayView && !param.IsCxxRefToPointer
                && param.PointerDepth == 1 && param.FunctionTypeSignature == nullptr
                && IsCxxRecord(ResolveTypeAlias(param.TypeName));
        };
        return isSingleClassPointer(fn) && isSingleClassPointer(dest)
            && ResolveTypeAlias(fn.TypeName) == ResolveTypeAlias(dest.TypeName);
}

std::string LLVMBackend::DescribeFuncPtrBindMismatch(const std::string& functionName,
        const LLVMBackend::TypeAndValue& fn, const LLVMBackend::TypeAndValue& dest,
        bool compareReturnOwnership) const
{
        std::string why = FuncPtrBindReason(AliasAlignedCallbackSig(fn, dest), dest, compareReturnOwnership);
        if (why.empty()) return "";
        return std::format("cannot bind function '{}' to function-pointer type '{}': '{}' is "
            "'{}' - {}. A function pointer is called with no conversion site, so the signature "
            "has to match.",
            SpellFunctionSymbol(*this, functionName), FuncPtrSpellingOf(dest),
            SpellFunctionSymbol(*this, functionName), FuncPtrSpellingOf(fn), why);
    }

std::string LLVMBackend::DescribeFuncPtrValueMismatch(const LLVMBackend::TypeAndValue& slot,
        const LLVMBackend::TypeAndValue& value) const
{
        TypeAndValue slotSignature = slot, valueSignature = value;
        if (slotSignature.Rare.get().FuncPtrReturnTypeName.empty() && !slotSignature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(slotSignature.TypeName))
                slotSignature = *encoded;
        if (valueSignature.Rare.get().FuncPtrReturnTypeName.empty() && !valueSignature.Pointer)
            if (const auto* encoded = GetEncodedClosureType(valueSignature.TypeName))
                valueSignature = *encoded;
        if (IsUnknownFatClosureSignature(valueSignature)
            && slotSignature.IsFunctionPointer && !slotSignature.IsThinFnPtr()
            && !slotSignature.Rare.get().FuncPtrReturnTypeName.empty())
            return std::format("function-pointer signature mismatch: slot takes '{}' but the fat "
                "closure's signature is unknown", FuncPtrSpellingOf(slotSignature));
        if (std::string why = DescribeFuncPtrVariadicMismatch(slotSignature, valueSignature); !why.empty())
            return why;
        if (!slotSignature.IsFunctionPointer || !valueSignature.IsFunctionPointer)
            return "";
        std::string why = FuncPtrBindReason(valueSignature, slotSignature, true);
        if (why.empty() && valueSignature.TypeName == "__closure_fat_ptr"
            && valueSignature.Rare.get().FuncPtrParams.size() < slotSignature.Rare.get().FuncPtrParams.size())
            why = std::format("it takes {} parameter(s) but the slot supplies {}; a Lambda<> value may carry captured state, and "
                "a closure's environment is its last argument, so the slot's extra arguments could be read as that "
                "state - wrap it in a lambda literal that takes the slot's parameters",
                valueSignature.Rare.get().FuncPtrParams.size(), slotSignature.Rare.get().FuncPtrParams.size());
        if (why.empty()) return "";
        return std::format("function-pointer signature mismatch: slot takes '{}' but the value is '{}' - {}",
            FuncPtrSpellingOf(slotSignature), FuncPtrSpellingOf(valueSignature), why);
    }

std::string LLVMBackend::DescribeFuncPtrValueMismatch(const LLVMBackend::TypeAndValue& slot,
        const NamedVariable& value) const
{
        TypeAndValue source = value.TypeAndValue;
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value.Primary))
            if (const auto* symbol = FindSymbolForFunction(fn))
                source = FuncPtrSigOfSymbol(*symbol);
        if (source.Rare.get().FuncPtrReturnTypeName.empty() && !source.Pointer)
            if (const auto* encoded = GetEncodedClosureType(source.TypeName))
                source = *encoded;
        if (source.Rare.get().FuncPtrReturnTypeName.empty())
            return IsUnknownFatClosureSignature(source)
                ? DescribeFuncPtrValueMismatch(slot, source) : "";
        if (FuncPtrFewerParamsCanAdapt(source, slot)
            && ((value.ClosureEnvKnownFree && !value.ClosureEnvProvenanceTainted)
                || value.IsExplicitMove
                || (value.Primary && llvm::isa<llvm::Function>(value.Primary))))
            return "";
        return DescribeFuncPtrValueMismatch(slot, source);
    }

std::string LLVMBackend::DescribeLambdaBindMismatch(const LLVMBackend::TypeAndValue& lambda,
        const LLVMBackend::TypeAndValue& slot) const
{
        std::string why = FuncPtrBindReason(lambda, slot, true);
        if (why.empty()) return "";
        return std::format("cannot bind this lambda of type '{}' to function-pointer type '{}' - {}. "
            "A lambda's parameters must match the slot it is bound to; it may take fewer parameters "
            "than the slot supplies.", FuncPtrSpellingOf(lambda), FuncPtrSpellingOf(slot), why);
    }

bool LLVMBackend::ArgumentIsFunctionPointerish(const NamedVariable& arg) const
{
        return arg.TypeAndValue.IsFunctionPointer
            || !arg.TypeAndValue.Rare.get().FuncPtrReturnTypeName.empty()
            || arg.TypeAndValue.TypeName == "__c_fn_ptr"
            || arg.TypeAndValue.TypeName == "__closure_fat_ptr"
            || IsEncodedClosureType(arg.TypeAndValue.TypeName)
            || (arg.BaseType && arg.BaseType->isStructTy()
                && llvm::isa<llvm::StructType>(arg.BaseType)
                && llvm::cast<llvm::StructType>(arg.BaseType)->getName() == "__closure_fat_ptr")
            || (arg.Primary && llvm::isa<llvm::Function>(arg.Primary));
    }

bool LLVMBackend::ArgumentIsCodeValue(const NamedVariable& arg, size_t occurrence) const
{
        if (FunctionPointerShapeOf(arg.TypeAndValue, &arg) != 0) return false;
        // A join is the one shape carrying no declared facts at all - resolve it through the
        // per-value ledger, keyed by the caller's occurrence (see the header comment).
        return ArgumentIsFunctionPointerish(arg) || JoinCarriesCodeValue(arg.Primary, occurrence);
    }

bool LLVMBackend::ConditionalArmIsCodeValue(const TypeAndValue& sourceType,
        llvm::Value* value, size_t occurrence) const
{
        if (value == nullptr || IsCodeValueDataCast(value, occurrence)) return false;
        if (JoinCarriesCodeValue(value, occurrence)) return true;
        if (FunctionPointerShapeOf(sourceType, nullptr) != 0) return false;
        NamedVariable source;
        source.Primary = value;
        source.TypeAndValue = sourceType;
        source.CastOccurrenceId = occurrence;
        return ArgumentIsFunctionPointerish(source)
            || (!sourceType.Pointer && ArgumentIsCodeValue(source, occurrence));
    }

bool LLVMBackend::ArgumentIsDataValue(const NamedVariable& arg) const
{
        if (!arg.TypeAndValue.Pointer) return false;
        return !ArgumentIsFunctionPointerish(arg);
    }

bool LLVMBackend::ParameterStoresData(const TypeAndValue& param) const
{
        if (param.IsFunctionPointer || IsEncodedClosureType(param.TypeName)) return false;
        return param.Pointer || param.TypeName == "string";
    }

bool LLVMBackend::ParameterAcceptsCodeValue(const TypeAndValue& param) const
{
        return param.IsFunctionPointer
            || param.TypeName == "__closure_fat_ptr"
            || IsEncodedClosureType(param.TypeName);
    }

bool LLVMBackend::CodeValueIntoDataDestination(const NamedVariable& src, const TypeAndValue& dest) const
{
        return ArgumentIsCodeValue(src, src.CastOccurrenceId) && ParameterStoresData(dest);
    }

std::string LLVMBackend::DescribeCodeValueIntoData(const std::string& spelling, const std::string& role,
                                          const std::string& castAdvice,
                                          const std::string& what) const
{
        std::string target = what.empty() ? std::string() : std::format(" {}", what);
        std::string msg = std::format("cannot {} a function-pointer or closure VALUE into{} data "
            "type '{}' - code does not convert to a data pointer", role, target, spelling);
        if (!castAdvice.empty())
            msg += std::format("; write an explicit '({})' cast if the raw code address is what "
                "you want", castAdvice);
        return msg;
    }

std::string LLVMBackend::DescribeCodeValueAsCompoundOperand(const std::string& spelling, const std::string& op,
                                                   bool destIsPointer) const
{
        return std::format("cannot use a function-pointer or closure VALUE as the right operand of "
            "'{}' on data type '{}' - {}", op, spelling,
            destIsPointer ? "a code address is not an offset"
                          : "a code address is not a value of that type");
    }

void LLVMBackend::LogGenericTypeArgsRequired(const std::string& displayName,
                                             const std::vector<std::string>& parameterNames) const
{
    std::string names;
    std::string exampleArgs;
    for (size_t i = 0; i < parameterNames.size(); ++i)
    {
        if (i != 0)
        {
            names += ", ";
            exampleArgs += ", ";
        }
        names += parameterNames[i];
        exampleArgs += "int";
    }
    const std::string count = std::format("{} type parameter{}", parameterNames.size(),
        parameterNames.size() == 1 ? "" : "s");
    LogErrorMessage("'{}' is a generic type; type arguments are required "
        "(expects {}: {}), e.g. {}",
        { displayName, count, names, displayName + "<" + exampleArgs + ">" });
}

bool LLVMBackend::IsCxxNamespaceFunctionName(const std::string& simpleName) const
{
        if (simpleName.empty() || simpleName.find('.') != std::string::npos) return false;
        // Every loop accepts only through IsCxxNamespace, a probe of cxxForeignNamespaces_.
        if (cxxForeignNamespaces_.empty()) return false;
        const std::string suffix = "." + simpleName;
        // Only a namespace member is an ADL target; a class's member (template) never is.
        auto inNamespace = [&](const std::string& name) {
            if (!name.ends_with(suffix) || name.starts_with("__cflat_")) return false;
            const std::string owner = name.substr(0, name.size() - suffix.size());
            return IsCxxNamespace(owner) && !IsCxxRecord(owner);
        };
        // A signature whose C++ types are not registered yet is deferred, so only the raw table has it.
        for (const auto& [name, entries] : cxxFunctionSignatures_)
            if (inNamespace(name)
                && std::any_of(entries.begin(), entries.end(), [](const CSigEntry& e) { return e.isCxx; }))
                return true;
        for (const auto& [name, symbols] : functionTable)
            if (inNamespace(name) && std::any_of(symbols.begin(), symbols.end(),
                    [](const FunctionSymbol& symbol) { return symbol.IsCxx && !symbol.IsMethod; }))
                return true;
        for (const auto& [name, templates] : cxxFunctionTemplates_)
            if (inNamespace(name) && !templates.empty()) return true;
        return false;
}
