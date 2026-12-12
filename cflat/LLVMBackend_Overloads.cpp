#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Demangle/Demangle.h>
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
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/Transforms/Instrumentation/AddressSanitizer.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/COFFImportFile.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/JSON.h>
#include <cstdint>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticHandler.h>
#pragma warning(pop)
#include <antlr4-runtime.h>

#include "platform/GeneratedParser.h"
#include "LLVMBackend.h"
#include "CxxSpelling.h"
#include "MainListener.h"
#include "GrammarTreeListener.h"
#include <filesystem>
#include <optional>
#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <charconv>

// A function-value array's element star: a view records it in ElemPointer, a fixed array in Pointer.
LLVM_ATTRIBUTE_NOINLINE static bool FunctionPointerViewElementPointerMismatch(
    const LLVMBackend::TypeAndValue& argument, const LLVMBackend::TypeAndValue& parameter)
{
    if (!argument.IsFunctionPointer || !parameter.IsFunctionPointer || !parameter.IsArrayView
        || !(argument.IsArrayView || argument.ConstArraySize > 0 || argument.AliasArraySize > 0))
        return false;
    return (argument.IsArrayView ? argument.ElemPointer
                                 : argument.Pointer || argument.ElemPointer)
        != parameter.ElemPointer;
}

static antlr4::tree::TerminalNode* RightmostTerminal(antlr4::tree::ParseTree* node)
{
    if (node == nullptr) return nullptr;
    if (auto* terminal = dynamic_cast<antlr4::tree::TerminalNode*>(node)) return terminal;
    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
        if (auto* terminal = RightmostTerminal(*it)) return terminal;
    return nullptr;
}

static antlr4::tree::TerminalNode* PreviousTerminal(antlr4::tree::ParseTree* node)
{
    auto* child = node;
    while (child != nullptr && child->parent != nullptr)
    {
        auto* parent = child->parent;
        auto it = std::find(parent->children.begin(), parent->children.end(), child);
        while (it != parent->children.begin() && it != parent->children.end())
        {
            --it;
            if (auto* terminal = RightmostTerminal(*it)) return terminal;
        }
        child = parent;
    }
    return nullptr;
}

bool LLVMBackend::IsImplicitIntegerPointeePointerConversion(
    const TypeAndValue& row, const TypeAndValue& to, bool includeDepthMismatch) const
{
    // A multi-dimensional array's row converts as the one-dimensional array it is.
    const TypeAndValue from = RowAsFixedArray(row);
    // Array-view destinations use their own element-compatibility diagnostic. A view or fixed
    // array source decays only when the destination is an ordinary pointer.
    if (to.IsArrayView) return false;
    auto decayed = [](const TypeAndValue& value) {
        TypeAndValue result = value;
        const bool fixedArrayObject = result.ConstArraySize > 0 && !result.IsArrayView
            && (!result.Pointer || result.PointerDepth > 0 || result.ElemPointer);
        if (result.IsArrayView || fixedArrayObject)
        {
            result.Pointer = true;
            result.IsArrayView = false;
            result.ConstArraySize = 0;
            result.ConstInnerDimensions.clear();
        }
        return result;
    };
    const TypeAndValue fromPointer = decayed(from);
    const TypeAndValue& toPointer = to;
    const bool functionPointerPair = fromPointer.IsFunctionPointer && toPointer.IsFunctionPointer;
    if ((!fromPointer.Pointer && !functionPointerPair) || (!toPointer.Pointer && !functionPointerPair)
        || fromPointer.CxxConstRef() || toPointer.CxxConstRef()
        || fromPointer.IsRvalueRef || toPointer.IsRvalueRef
        || fromPointer.IsCxxRefToPointer || toPointer.IsCxxRefToPointer)
        return false;

    const bool fromFixedArraySource = from.ConstArraySize > 0 && !from.IsArrayView
        && (!from.Pointer || from.PointerDepth > 0 || from.ElemPointer);
    int fromDepth = fromFixedArraySource
        ? from.ElementPointerDepth() + 1 : fromPointer.ValuePointerDepth();
    const int toDepth = toPointer.ValuePointerDepth();
    auto resolvedPointee = [&](const TypeAndValue& value) {
        std::string resolved = ResolveTypeAlias(value.TypeName);
        std::string manglingAlias = ResolveManglingPointerAlias(resolved);
        if (!manglingAlias.empty()) resolved = std::move(manglingAlias);
        std::string backing = GetEnumBackingType(resolved);
        return backing.empty() ? resolved : ResolveTypeAlias(backing);
    };
    std::string fromBase = resolvedPointee(fromPointer);
    const std::string toBase = resolvedPointee(toPointer);
    // A unique<T> element adds a raw T* level only when the destination is T*, not unique<T>*.
    if (fromFixedArraySource && IsCoreUniqueType(fromBase))
    {
        const std::string pointee = MangledGenericArgument(*this, fromBase);
        if (!pointee.empty())
        {
            TypeAndValue pointeeType;
            pointeeType.TypeName = pointee;
            const std::string pointeeBase = resolvedPointee(pointeeType);
            if (pointeeBase == toBase)
            {
                fromBase = pointeeBase;
                ++fromDepth;
            }
        }
    }
    const bool functionPointerDepthComparable = functionPointerPair
        && !from.IsArrayView && !to.IsArrayView && !from.IsSimd && !to.IsSimd
        && !from.IsInterface && !to.IsInterface && !from.IsInterfacePointer && !to.IsInterfacePointer
        && (from.ConstArraySize == 0 || fromFixedArraySource) && to.ConstArraySize == 0
        && to.ConstInnerDimensions.empty();
    const bool fromDepthRecorded = fromFixedArraySource
        ? fromDepth > 0 : from.PointerDepth > 0 || from.ElemPointer || functionPointerDepthComparable;
    const bool toDepthRecorded = to.PointerDepth > 0 || to.ElemPointer || functionPointerDepthComparable;
    const bool depthComparable = !from.IsArrayView && !to.IsArrayView
        && !from.IsSimd && !to.IsSimd && !from.IsInterface && !to.IsInterface
        && !from.IsInterfacePointer && !to.IsInterfacePointer
        && !from.IsFunctionPointer && !to.IsFunctionPointer
        && (from.ConstArraySize == 0 || fromFixedArraySource)
        && to.ConstArraySize == 0 && to.ConstInnerDimensions.empty();
    // A generic pointer alias can share its spelling with a concrete struct registered later.
    // In that shadowed case the scan-only alias table cannot prove either TypeAndValue's base.
    const bool fromShadowedPointerAlias = !ResolveManglingPointerAlias(from.TypeName).empty()
        && dataStructures.contains(from.TypeName);
    const bool toShadowedPointerAlias = !ResolveManglingPointerAlias(to.TypeName).empty()
        && dataStructures.contains(to.TypeName);
    if ((depthComparable || functionPointerDepthComparable)
        && !fromShadowedPointerAlias && !toShadowedPointerAlias
        && fromDepthRecorded && toDepthRecorded
        && !fromBase.empty() && !toBase.empty())
    {
        // C's void* carrier converts to and from any object pointer, including T**. A void**
        // is instead a pointer to a void* object and cannot convert to T**.
        const bool voidCarrier = (fromBase == "void" && fromDepth == 1)
            || (toBase == "void" && toDepth == 1);
        if (voidCarrier && !from.IsFunctionPointer && !to.IsFunctionPointer) return false;
        if (fromBase == "void" || toBase == "void")
            return fromBase != toBase || (includeDepthMismatch && fromDepth != toDepth);
        // Taking the address of unique<T>'s owner slot produces the raw T** carrier expected by
        // C++ out-parameters, even though the source TypeAndValue still names unique<T>.
        if (IsCoreUniqueType(fromBase)
            && MangledGenericArgument(*this, fromBase) == toBase
            && fromDepth + 1 == toDepth)
            return false;
        if (fromDepth != toDepth) return includeDepthMismatch;
    }
    // `long` is the target's C long: C headers bind it as the same-width iN, so the two match.
    if (fromBase.empty() || toBase.empty() || fromBase == "void" || toBase == "void"
        || CanonicalPointeeTypeName(fromBase) == CanonicalPointeeTypeName(toBase))
        return false;

    // The pointee conversion applies only when both pointers have the same indirection depth.
    if (fromPointer.ValuePointerDepth() != toPointer.ValuePointerDepth())
        return false;

    auto isInteger = [&](const std::string& name) {
        if (name == "bool") return true;
        TypeAndValue type;
        type.TypeName = name;
        return type.IsInteger() != -1 || type.IsUnsignedInteger() != -1;
    };
    // Unrelated floating pointees are refused too (T80). simd pointees keep their own rules, so
    // the floating widening never reaches them.
    auto isFloating = [&](const std::string& name) {
        TypeAndValue type;
        type.TypeName = name;
        return type.IsFloatingPoint() != -1;
    };
    const bool integerPair = isInteger(fromBase) && isInteger(toBase);
    const bool floatingPair = !from.IsSimd && !to.IsSimd
        && (isInteger(fromBase) || isFloating(fromBase))
        && (isInteger(toBase) || isFloating(toBase));
    if (!integerPair && !floatingPair) return false;

    // char, i8 and u8 are distinct pointees (char signedness differs by target), so char <-> i8/u8
    // is refused like every other integer pair (T89 stage 2).
    return true;
}

std::string LLVMBackend::ImplicitIntegerPointeeConversionText(
    const TypeAndValue& row, const TypeAndValue& to) const
{
    const TypeAndValue from = RowAsFixedArray(row);
    auto decayed = [](const TypeAndValue& value) {
        TypeAndValue result = value;
        const bool fixedArrayObject = result.ConstArraySize > 0 && !result.IsArrayView
            && (!result.Pointer || result.PointerDepth > 0 || result.ElemPointer);
        if (result.IsArrayView || fixedArrayObject)
        {
            result.Pointer = true;
            result.IsArrayView = false;
            result.ConstArraySize = 0;
            result.ConstInnerDimensions.clear();
        }
        return result;
    };
    const TypeAndValue fromPointer = decayed(from);
    const bool fromFixedArraySource = from.ConstArraySize > 0 && !from.IsArrayView
        && (!from.Pointer || from.PointerDepth > 0 || from.ElemPointer);
    int fromDepth = fromFixedArraySource
        ? from.ElementPointerDepth() + 1 : fromPointer.ValuePointerDepth();
    if (fromFixedArraySource && IsCoreUniqueType(ResolveTypeAlias(from.TypeName)))
    {
        auto resolvedPointee = [&](const TypeAndValue& value) {
            std::string resolved = ResolveTypeAlias(value.TypeName);
            std::string manglingAlias = ResolveManglingPointerAlias(resolved);
            if (!manglingAlias.empty()) resolved = std::move(manglingAlias);
            std::string backing = GetEnumBackingType(resolved);
            return backing.empty() ? resolved : ResolveTypeAlias(backing);
        };
        TypeAndValue pointeeType;
        pointeeType.TypeName = MangledGenericArgument(*this, ResolveTypeAlias(from.TypeName));
        if (!pointeeType.TypeName.empty()
            && resolvedPointee(pointeeType) == resolvedPointee(to))
            ++fromDepth;
    }
    const int toDepth = to.ValuePointerDepth();
    auto spell = [&](const TypeAndValue& value) {
        std::string result = value.IsFunctionPointer
            ? SpellTypeForSymbolDump(*this, value) : SpellDiagnosticType(*this, value);
        if (value.ConstArraySize > 0)
        {
            result += std::format("[{}]", value.ConstArraySize);
            for (const uint64_t dimension : value.ConstInnerDimensions)
                result += std::format("[{}]", dimension);
        }
        return result;
    };
    const std::string toType = spell(to);
    if (from.Pointer && from.ConstArraySize > 0 && !from.ConstInnerDimensions.empty()
        && !from.IsArrayView)
        return std::format("cannot convert '{}' to '{}' implicitly: a multi-dimensional array "
                           "decays to a pointer to its first row", spell(from), toType);
    if (fromDepth != toDepth)
    {
        const std::string fromType = spell(fromFixedArraySource ? from : fromPointer);
        return std::format("cannot convert '{}' to '{}' implicitly: the pointer depths differ; "
                           "use an explicit cast '({})p'", fromType, toType, toType);
    }
    // A pointee mismatch keeps the decayed spelling; only the source pointer type matters there.
    const std::string fromType = spell(fromPointer);
    return std::format("cannot convert '{}' to '{}' implicitly: the pointee types differ; "
                       "use an explicit cast '({})p'", fromType, toType, toType);
}

bool LLVMBackend::IsImplicitUnrelatedStructPointeeConversion(
    const TypeAndValue& row, const TypeAndValue& to, bool cxxRecordArmOnly, bool ownerTypes) const
{
    // A multi-dimensional array's row converts as the one-dimensional array it is.
    const TypeAndValue from = RowAsFixedArray(row);
    // Plain object pointers at equal depth >= 1 only; views, interfaces, function pointers, simd
    // and C++ reference shapes keep their own rules. A fixed array / view source decays to T*.
    auto plainPointer = [](const TypeAndValue& t) {
        return !t.IsFunctionPointer && !t.IsInterface && !t.IsInterfacePointer && !t.IsSimd
            && !t.CxxConstRef() && !t.IsRvalueRef && !t.IsCxxRefToPointer && !t.IsCxxNullptrT
            && t.ConstInnerDimensions.empty();
    };
    if (!plainPointer(from) || !plainPointer(to) || to.IsArrayView || to.ConstArraySize != 0
        || !to.Pointer)
        return false;
    // Equal depths only (T* vs U*, T** vs U**); a depth mismatch has its own diagnostic.
    const bool fromDecays = from.IsArrayView
        || (from.ConstArraySize > 0 && (!from.Pointer || from.PointerDepth > 0 || from.ElemPointer));
    if (!fromDecays && !from.Pointer) return false;
    const int fromDepth = fromDecays ? from.ElementPointerDepth() + 1 : from.ValuePointerDepth();
    if (fromDepth < 1 || fromDepth != to.ValuePointerDepth()) return false;
    auto resolvedPointee = [&](const TypeAndValue& value) {
        std::string resolved = ResolveTypeAlias(value.TypeName);
        std::string manglingAlias = ResolveManglingPointerAlias(resolved);
        if (!manglingAlias.empty()) resolved = std::move(manglingAlias);
        std::string backing = GetEnumBackingType(resolved);
        return backing.empty() ? resolved : ResolveTypeAlias(backing);
    };
    const std::string fromBase = resolvedPointee(from);
    const std::string toBase = resolvedPointee(to);
    if (fromBase.empty() || toBase.empty() || fromBase == toBase
        || CanonicalPointeeTypeName(fromBase) == CanonicalPointeeTypeName(toBase))
        return false;
    // A generic pointer alias shadowed by a same-spelled struct cannot prove its base.
    if ((!ResolveManglingPointerAlias(from.TypeName).empty() && dataStructures.contains(from.TypeName))
        || (!ResolveManglingPointerAlias(to.TypeName).empty() && dataStructures.contains(to.TypeName)))
        return false;
    // A store refuses `&str` into `char*` and `&u` into `T*` like a call; elsewhere the owner slot
    // address stays a raw carrier.
    auto nativeStruct = [&](const std::string& name) {
        return dataStructures.contains(name) && !IsCxxRecord(name)
            && generatedCxxRecords_.count(name) == 0 && (ownerTypes || !IsCoreUniqueType(name))
            && !IsInterfaceType(name) && (ownerTypes || name != "string") && name != "string_view";
    };
    auto primitive = [&](const std::string& name) {
        return IsPrimitiveTypeName(name) && name != "void";
    };
    // C++ records: refuse only a pair with no base route either way and no unknown class on
    // the walk (a route, even virtual or private, stays PTRSAFE's conversion).
    auto cxxRecord = [&](const std::string& name) {
        return IsCxxRecord(name) && dataStructures.contains(name);
    };
    auto unrelatedCxxRecords = [&](const std::string& a, const std::string& b) {
        const CxxBaseRoutes up = CollectCxxBaseRoutes(a, b, false);
        const CxxBaseRoutes down = CollectCxxBaseRoutes(b, a, false);
        return !up.Found() && !down.Found() && !up.unknown && !down.unknown;
    };
    const bool fromCxx = cxxRecord(fromBase);
    const bool toCxx = cxxRecord(toBase);
    if (fromCxx || toCxx)
    {
        if (fromCxx && toCxx) return unrelatedCxxRecords(fromBase, toBase);
        const std::string& other = fromCxx ? toBase : fromBase;
        return nativeStruct(other) || primitive(other);
    }
    if (cxxRecordArmOnly) return false;
    return (nativeStruct(fromBase) && (nativeStruct(toBase) || primitive(toBase)))
        || (primitive(fromBase) && nativeStruct(toBase));
}

void LLVMBackend::RejectImplicitIntegerPointeePointerConversion(
    const TypeAndValue& from, const TypeAndValue& to)
{
    if (!IsImplicitIntegerPointeePointerConversion(from, to)) return;
    if (from.IsSimd || to.IsSimd) return;
    LogError(ImplicitIntegerPointeeConversionText(from, to));
}

void LLVMBackend::RejectImplicitPointeePointerStore(const TypeAndValue& from, const TypeAndValue& to)
{
    if (from.IsSimd || to.IsSimd) return;
    if (IsImplicitIntegerPointeePointerConversion(from, to)
        || IsFixedArrayPointerDepthMismatch(RowAsFixedArray(from), to))
        LogError(ImplicitIntegerPointeeConversionText(from, to));
    else if (IsImplicitUnrelatedStructPointeeConversion(from, to))
        LogError(ImplicitIntegerPointeeConversionText(DecayedPointeeSource(from, to), to));
}

void LLVMBackend::RejectImplicitPointeePointerStore(const NamedVariable& from, const TypeAndValue& to)
{
    const TypeAndValue& source = from.TypeAndValue;
    if (source.IsSimd || to.IsSimd) return;
    // `&object` is a proven single pointer: a `T**` slot is a depth mismatch, as at a call.
    const bool plainDestination = to.Pointer && !to.IsArrayView && !to.IsFunctionPointer
        && !to.IsInterface && !to.IsInterfacePointer && !to.IsAlias && !to.IsRvalueRef
        && !to.IsCxxRefToPointer && !to.CxxConstRef() && to.ConstArraySize == 0
        && to.ConstInnerDimensions.empty();
    if (plainDestination && from.AddressOfObjectDepthRefuses(to))
        LogError(ImplicitIntegerPointeeConversionText(source, to));
    if (TypeAndValue shown; IsNonCharPointerValueIntoString(from, to, &shown))
        LogError(NonCharPointerIntoStringText(shown));
    if (IsImplicitIntegerPointeePointerConversion(source, to)
        || IsFixedArrayPointerDepthMismatch(RowAsFixedArray(source), to))
        LogError(ImplicitIntegerPointeeConversionText(source, to));
    else if (IsImplicitUnrelatedStructPointeeConversion(source, to, false, /*ownerTypes*/ true))
        LogError(ImplicitIntegerPointeeConversionText(DecayedPointeeSource(source, to), to));
}

bool LLVMBackend::IsNonCharPointerIntoString(const TypeAndValue& from, const TypeAndValue& to) const
{
    // Only a literal, `char*` or `const char*` reaches operator string(const char*) as text.
    if (to.Pointer || to.ElemPointer || to.IsArrayView || to.IsAlias || to.ConstArraySize != 0
        || !to.ConstInnerDimensions.empty() || ResolveTypeAlias(to.TypeName) != "string")
        return false;
    if (!(from.Pointer || from.ElemPointer) || !from.DepthIsAboutThisValue() || from.TypeName.empty()
        || from.IsAlias || from.IsRvalueRef || from.CxxConstRef() || from.IsCxxRefToPointer
        || from.IsCxxNullptrT)
        return false;
    return ResolveTypeAlias(from.TypeName) != "char" || from.ValuePointerDepth() != 1;
}

bool LLVMBackend::IsNonCharPointerValueIntoString(const NamedVariable& from, const TypeAndValue& to,
                                                  TypeAndValue* shown) const
{
    if (from.IsStringLiteral || IsStringLiteralGlobal(from.Primary)) return false;
    // A call argument may carry its pointee only as the inferred source name.
    TypeAndValue source = from.HasOriginalArgumentType ? from.OriginalArgumentType : from.TypeAndValue;
    if (source.Pointer && source.TypeName.empty() && !from.InferSourceTypeName.empty())
        source.TypeName = from.InferSourceTypeName;
    if (!IsNonCharPointerIntoString(source, to)) return false;
    if (shown != nullptr) *shown = source;
    return true;
}

std::string LLVMBackend::NonCharPointerIntoStringText(const TypeAndValue& from) const
{
    return std::format("cannot convert '{}' to 'string' implicitly: only a string literal, 'char*' or "
                       "'const char*' converts; use an explicit cast '(char*)p'",
                       SpellTypeForSymbolDump(*this, from));
}

// Spell an array / view source as the pointer it decays to (`NY*[2]` -> `NY**`).
LLVMBackend::TypeAndValue LLVMBackend::DecayedPointeeSource(const TypeAndValue& row,
                                                           const TypeAndValue& to)
{
    const TypeAndValue from = RowAsFixedArray(row);
    if (!from.IsArrayView && from.ConstArraySize <= 0) return from;
    TypeAndValue source;
    source.TypeName = from.TypeName;
    source.Pointer = true;
    source.PointerDepth = to.ValuePointerDepth();
    return source;
}

LLVMBackend::TypeAndValue LLVMBackend::RowAsFixedArray(const TypeAndValue& row)
{
    // A row of a multi-dimensional array (`arr[1]` of `D[2][2]`) carries its own dimensions as
    // inner ones with no leading size; spell it as the array it is (`D[2]`).
    // A pointer-element row (`pp[1]` of `int*[2][2]`) records its element depth.
    TypeAndValue value = row;
    if (value.ConstArraySize == 0 && !value.ConstInnerDimensions.empty() && !value.IsArrayView
        && (!value.Pointer || value.PointerDepth > 0 || value.ElemPointer))
    {
        value.ConstArraySize = value.ConstInnerDimensions.front();
        value.ConstInnerDimensions.erase(value.ConstInnerDimensions.begin());
    }
    return value;
}

bool LLVMBackend::IsFixedArrayPointerDepthMismatch(const TypeAndValue& array,
                                                    const TypeAndValue& to) const
{
    const bool fixedArray = !array.IsArrayView && array.ConstArraySize > 0 && !array.IsSimd
        && !array.IsInterface && !array.IsInterfacePointer && !array.IsFunctionPointer
        && (!array.Pointer || array.PointerDepth > 0 || array.ElemPointer);
    const bool plainPointer = to.Pointer && !to.IsArrayView && !to.IsFunctionPointer && !to.IsSimd
        && !to.IsInterface && !to.IsInterfacePointer && !to.IsAlias && !to.IsRvalueRef
        && !to.IsCxxRefToPointer && to.ConstArraySize == 0 && to.ConstInnerDimensions.empty();
    if (!fixedArray || !plainPointer || array.TypeName.empty() || to.TypeName.empty()
        || IsCoreUniqueType(ResolveTypeAlias(array.TypeName)))
        return false;
    const int toDepth = to.ValuePointerDepth();
    if (toDepth == 1 && !to.ElemPointer && ResolveTypeAlias(to.TypeName) == "void") return false;
    // A pointer-element array of arrays decays to a pointer to a row, never to `T**`.
    if (array.Pointer && !array.ConstInnerDimensions.empty()) return true;
    // A deeper array into a shallower pointer (`T*[2]` into `T*`) keeps its own depth diagnostic.
    const int fromDepth = array.Pointer ? array.ElementPointerDepth() + 1 : 1;
    return fromDepth < toDepth;
}

LLVMBackend::TypeAndValue LLVMBackend::ArrayDecayedPointer(const TypeAndValue& row)
{
    const TypeAndValue value = RowAsFixedArray(row);
    // The decay shape IsImplicitUnrelatedStructPointeeConversion reads: a struct element array,
    // or a pointer element array with a recorded element depth.
    if (value.ConstArraySize <= 0 || !value.ConstInnerDimensions.empty() || value.IsArrayView
        || value.IsSimd || value.IsInterface || value.IsInterfacePointer || value.IsFunctionPointer
        || (value.Pointer && value.PointerDepth == 0 && !value.ElemPointer))
        return row;
    const int depth = value.Pointer ? value.ElementPointerDepth() + 1 : 1;
    TypeAndValue decayed = value;
    decayed.ConstArraySize = 0;
    decayed.Pointer = true;
    decayed.PointerDepth = depth;
    decayed.ElemPointer = depth >= 2;
    return decayed;
}

LLVMBackend::TypeAndValue LLVMBackend::CxxArrayArgumentPointer(const NamedVariable& arg,
                                                               llvm::Value* value) const
{
    TypeAndValue type = arg.TypeAndValue;
    // A fixed-array argument (or a row `arr[1]` of a multi-dimensional one) arrives unnamed; its
    // C++ element class is the IR array's element.
    if ((type.ConstArraySize > 0 || !type.ConstInnerDimensions.empty()) && type.TypeName.empty()
        && !type.Pointer)
        for (llvm::Value* source : { arg.Storage, arg.Primary, value })
        {
            llvm::Type* stored = nullptr;
            if (auto* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(source))
                stored = alloca->getAllocatedType();
            else if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(source))
                stored = global->getValueType();
            else if (auto* gep = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(source))
                stored = llvm::isa<llvm::ArrayType>(gep->getResultElementType())
                    ? gep->getResultElementType() : gep->getSourceElementType();
            auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(stored);
            auto* record = array != nullptr
                ? llvm::dyn_cast<llvm::StructType>(array->getElementType()) : nullptr;
            if (record != nullptr && record->hasName() && IsCxxRecord(record->getName().str()))
            {
                type.TypeName = record->getName().str();
                break;
            }
        }
    return ArrayDecayedPointer(type);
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

// ---- Definitions moved out of LLVMBackend.h (Overloads) ----

// The '*' count a diagnostic prints for a value type. Array/view/simd/fat shapes spell it about
// their ELEMENT rather than themselves.
static std::string PointerStars(const LLVMBackend::TypeAndValue& tv)
{
    if (!tv.Pointer) return "";
    return std::string(std::max(tv.ValuePointerDepth(), 1), '*');
}

static bool NormalizeCxxCharPointerJoin(const LLVMBackend& backend,
                                        LLVMBackend::NamedVariable& arg)
{
    if (arg.Primary == nullptr || !arg.Primary->getType()->isPointerTy()
        || !backend.JoinIsCharPointer(arg.Primary))
        return false;
    LLVMBackend::TypeAndValue& source = arg.TypeAndValue;
    source.TypeName = "char";
    source.Pointer = true;
    source.ElemPointer = false;
    source.IsArrayView = false;
    source.IsFunctionPointer = false;
    source.CxxRefLevel = -1;
    source.IsAlias = false;
    source.IsRvalueRef = false;
    source.IsCxxRefToPointer = false;
    return true;
}

static bool ContainsViewOrPointer(
                                  const std::unordered_map<std::string, LLVMBackend::StructData>& structures,
                                  const LLVMBackend::TypeAndValue& type,
                                  std::unordered_set<std::string>& visiting)
{
    if (type.IsArrayView || type.Pointer || type.PointerDepth > 0 || type.ElemPointer || type.IsAlias)
        return true;
    auto structure = structures.find(type.TypeName);
    if (structure == structures.end() || !visiting.insert(type.TypeName).second)
        return false;
    for (const auto& field : structure->second.StructFields)
        if (ContainsViewOrPointer(structures, field, visiting))
        {
            visiting.erase(type.TypeName);
            return true;
        }
    visiting.erase(type.TypeName);
    return false;
}

static bool MayHandOutViewOrPointer(
                                    const std::unordered_map<std::string, LLVMBackend::StructData>& structures,
                                    const LLVMBackend::FunctionSymbol& method)
{
    std::unordered_set<std::string> visiting;
    if (method.ReturnsAlias || ContainsViewOrPointer(structures, method.ReturnType, visiting))
        return true;
    for (size_t i = 1; i < method.Parameters.size(); ++i)
    {
        const auto& param = method.Parameters[i];
        if (param.PointerDepth >= 2 || param.ElemPointer || param.IsCxxRefToPointer)
            return true;
        if (param.IsAlias && ContainsViewOrPointer(structures, param, visiting))
            return true;
    }
    return false;
}

static LLVMBackend::TypeAndValue ReceiverPathPointee(const LLVMBackend::TypeAndValue& type)
{
    LLVMBackend::TypeAndValue element = type;
    element.ConstArraySize = 0;
    element.ConstMask = 0;
    if (type.IsArrayView)
    {
        element.IsArrayView = false;
        element.Pointer = type.ElementPointerDepth() > 0;
        element.PointerDepth = type.ElementPointerDepth();
    }
    else if (type.ValuePointerDepth() >= 2)
    {
        element.Pointer = true;
        element.PointerDepth = type.ValuePointerDepth() - 1;
    }
    else
    {
        element.Pointer = false;
        element.PointerDepth = 0;
    }
    element.ElemPointer = element.Pointer && element.PointerDepth >= 2;
    return element;
}

bool LLVMBackend::ReceiverMayHandOutViewOrPointer(const FunctionSymbol& method)
{
    auto fieldOf = [&](const std::string& structName, const std::string& name,
                       TypeAndValue& out) {
        auto structure = dataStructures.find(structName);
        if (structure == dataStructures.end()) return false;
        for (const auto& field : structure->second.StructFields)
            if (field.VariableName == name) { out = field; return true; }
        return false;
    };
    auto receiverRooted = [&](const std::string& owner, const ReceiverScanFacts& facts,
                              const ReceiverPath& path, int depth, auto&& self) -> bool {
        if (depth > 16) return false;
        if (path.Result >= 0)
        {
            if (static_cast<size_t>(path.Result) >= facts.Results.size()) return false;
            return self(owner, facts, facts.Results[path.Result].Receiver, depth + 1, self);
        }
        if (path.IsThis) return true;
        TypeAndValue type;
        return fieldOf(facts.StructName, path.Root, type);
    };
    auto callTargets = [&](const std::string& owner, const ReceiverScanFacts& facts,
                           const ReceiverScanFacts::Call& call) {
        std::vector<const FunctionSymbol*> targets;
        if (call.Implicit)
        {
            TypeAndValue field;
            if (fieldOf(facts.StructName, call.Member, field)) return targets;
        }
        else if (!receiverRooted(owner, facts, call.Receiver, 0, receiverRooted)
                 || !call.Receiver.IsThis || !call.Receiver.Steps.empty())
            return targets;

        const std::string& receiverType = facts.StructName;
        if (auto body = receiverCallResolution_.find(owner); body != receiverCallResolution_.end())
            if (auto at = body->second.find(call.Site); at != body->second.end())
            {
                const auto addSelected = [&](const std::vector<FunctionSymbol>& overloads) {
                    for (const auto& candidate : overloads)
                        if (candidate.UniqueName == at->second.second
                            && IsNativeReceiverMethod(candidate)
                            && candidate.Parameters.front().TypeName == receiverType)
                            targets.push_back(&candidate);
                };
                if (auto overloads = functionTable.find(at->second.first); overloads != functionTable.end())
                    addSelected(overloads->second);
                return targets;
            }

        auto overloads = functionTable.find(call.Member);
        if (overloads == functionTable.end()) return targets;
        for (const auto& candidate : overloads->second)
            if (IsNativeReceiverMethod(candidate) && candidate.Parameters.front().TypeName == receiverType
                && (candidate.Parameters.size() - 1 >= call.Arity || candidate.Variadic))
                targets.push_back(&candidate);
        return targets;
    };
    auto pathMayCarry = [&](const std::string& owner, const ReceiverScanFacts& facts,
                            const ReceiverPath& path, bool addressOf) {
        std::vector<TypeAndValue> types;
        if (path.Result >= 0)
        {
            if (static_cast<size_t>(path.Result) >= facts.Results.size()) return false;
            const auto& call = facts.Results[path.Result];
            if (!receiverRooted(owner, facts, call.Receiver, 0, receiverRooted)) return false;
            const auto targets = callTargets(owner, facts, call);
            for (const auto* target : targets)
            {
                if (addressOf || (target->ReturnsAlias && path.Steps.empty())) return true;
                TypeAndValue type = target->ReturnType;
                type.IsAlias = false;
                types.push_back(type);
            }
        }
        else
        {
            TypeAndValue type;
            if (path.IsThis) type.TypeName = facts.StructName;
            else if (!fieldOf(facts.StructName, path.Root, type)) return false;
            if (addressOf) return true;
            types.push_back(type);
        }

        for (auto& type : types)
        {
            bool valid = true;
            for (const auto& step : path.Steps)
            {
                if (step == "=")
                {
                    std::unordered_set<std::string> visiting;
                    if (!ContainsViewOrPointer(dataStructures, type, visiting)) { valid = false; break; }
                    continue;
                }
                if (step.starts_with(".") || step.starts_with("->"))
                {
                    const bool arrow = step.starts_with("->");
                    if (arrow || (type.Pointer && type.ConstArraySize == 0))
                    {
                        if (!type.Pointer) { valid = false; break; }
                        type = ReceiverPathPointee(type);
                    }
                    if (type.Pointer || type.IsArrayView
                        || !fieldOf(type.TypeName, step.substr(arrow ? 2 : 1), type))
                    { valid = false; break; }
                    continue;
                }
                if (step == "[]")
                {
                    if (type.ConstArraySize > 0 && !type.Pointer)
                    {
                        type.ConstArraySize = 0;
                        type.Pointer = type.ValuePointerDepth() > 0;
                        type.PointerDepth = type.ValuePointerDepth();
                        type.ElemPointer = false;
                    }
                    else if (type.Pointer || type.IsArrayView)
                        type = ReceiverPathPointee(type);
                    else { valid = false; break; }
                    continue;
                }
                if (step == "*")
                {
                    if (!type.Pointer && !type.IsArrayView) { valid = false; break; }
                    type = ReceiverPathPointee(type);
                    continue;
                }
                valid = false;
                break;
            }
            if (!valid) continue;
            if (addressOf) return true;
            std::unordered_set<std::string> visiting;
            if (ContainsViewOrPointer(dataStructures, type, visiting)) return true;
        }
        return false;
    };

    std::unordered_map<std::string, bool> memo;
    std::unordered_set<std::string> visiting;
    std::function<bool(const FunctionSymbol&)> visit = [&](const FunctionSymbol& current) {
        if (auto found = memo.find(current.UniqueName); found != memo.end()) return found->second;
        if (!visiting.insert(current.UniqueName).second) return false;
        bool result = MayHandOutViewOrPointer(dataStructures, current);
        auto facts = receiverScanFacts_.find(current.UniqueName);
        if (facts != receiverScanFacts_.end())
        {
            for (const auto& store : facts->second.OutwardViewStores)
                if (pathMayCarry(current.UniqueName, facts->second, store.Source, store.AddressOf))
                { result = true; break; }
            if (!result)
                for (const auto& call : facts->second.Calls)
                {
                    if (!call.Implicit && (!call.Receiver.IsThis || !call.Receiver.Steps.empty())) continue;
                    for (const auto* target : callTargets(current.UniqueName, facts->second, call))
                        if (visit(*target)) { result = true; break; }
                    if (result) break;
                }
        }
        visiting.erase(current.UniqueName);
        memo[current.UniqueName] = result;
        return result;
    };
    return visit(method);
}

// CxxConversionRank::cv for a pointer binding: bit 0 is the pointee const added; a pointer
// reference sets kCvPointerRef, and kCvReferentConst when its referent is const (`T* const&`).
constexpr int kCvReferentConst = 4;
constexpr int kCvPointerRef = 8;

// The type name a pointer argument ranks by. An unnamed primitive pointer (`char* p`) has an
// empty TypeName; a C++ pointer reference reads its source name, as the by-value path does.
LLVM_ATTRIBUTE_NOINLINE static const std::string& PointerArgumentTypeName(
    const LLVMBackend::NamedVariable& arg, const LLVMBackend::TypeAndValue& param)
{
    if (!param.IsCxxRefToPointer || !arg.TypeAndValue.TypeName.empty())
        return arg.TypeAndValue.TypeName;
    return arg.InferSourceTypeName;
}

// A multi-level pointer argument (`int** pp`) records no pointee name; its declared pointee is
// only in InferSourceTypeName. Judged by that name so the by-value branch can rank it.
LLVM_ATTRIBUTE_NOINLINE static const std::string& MultiLevelPointerArgumentTypeName(
    const LLVMBackend::NamedVariable& arg, const LLVMBackend::TypeAndValue& param)
{
    const std::string& name = PointerArgumentTypeName(arg, param);
    if (name.empty() && param.ValuePointerDepth() >= 2)
        return arg.InferSourceTypeName;
    return name;
}

// C++ ranks `T*&` above `T*const&` for a modifiable lvalue pointer, and lets only `T*const&`
// bind a pointer rvalue. 0 = the overload C++ picks, 1 = viable but worse.
static int CxxRefToPointerScore(const LLVMBackend::NamedVariable& arg, bool paramIsConstRef)
{
    const bool argIsLvalue = arg.Storage != nullptr && !arg.IsRvalue;
    return (argIsLvalue != paramIsConstRef) ? 0 : 1;
}

// A pointer rvalue (nullptr, a null constant, or a narrow string literal) binds a C++ `T* const&`
// through a temporary holding the converted pointer. It ranks as the by-value pointer conversion
// does, so the pair ties and clang reports the call ambiguous. A non-const `T*&` never binds an
// rvalue and is left unjudged. Returns false when the argument is not such a pointer rvalue.
LLVM_ATTRIBUTE_NOINLINE static bool CxxConstPointerReferenceRvalueRank(
    const LLVMBackend::TypeAndValue& param, const std::string& spelling, bool nullConstant,
    bool stringLiteral, LLVMBackend::CxxConversionRank& out)
{
    if (!param.IsCxxRefToPointer || !param.CxxConstRef() || param.IsRvalueRef
        || param.IsFunctionPointer || param.IsArrayView || param.IsInterface
        || param.ValuePointerDepth() < 1)
        return false;
    if (nullConstant)
    {
        out.rank = 2;
        out.cxxViable = true;
        out.from = "nullptr";
        return true;
    }
    if (!stringLiteral || param.TypeName != "char") return false;
    // `const char[N]` converts to `const char*` only: a `char* const&` target is not viable.
    const bool targetPointeeConst = param.PointeeConstBit() || spelling.rfind("const ", 0) == 0;
    out.from = "char";
    if (!targetPointeeConst)
    {
        out.rank = LLVMBackend::kCxxNonViableRank;
        return true;
    }
    // Same keys as the by-value literal path (cvBase "char", cv 0) once the reference bits are
    // masked, so the two overloads tie on conversion and fall to the reference-mix check.
    out.rank = 0;
    out.cvBase = "char";
    out.cv = kCvPointerRef | kCvReferentConst;
    out.cxxViable = true;
    return true;
}

LLVM_ATTRIBUTE_NOINLINE static bool HasEquivalentCxxByValuePointerCandidate(
    const std::vector<std::pair<std::vector<LLVMBackend::NamedVariable>,
                                LLVMBackend::FunctionSymbol>>& candidates,
    size_t paramIndex, const LLVMBackend::TypeAndValue& referenceParam)
{
    for (const auto& entry : candidates)
    {
        const auto& candidate = entry.second;
        if (!candidate.IsCxx || paramIndex >= candidate.Parameters.size()) continue;
        const auto& param = candidate.Parameters[paramIndex];
        if (param.Pointer && !param.IsArrayView && !param.IsAlias && !param.IsRvalueRef
            && !param.IsCxxRefToPointer && param.TypeName == referenceParam.TypeName
            && param.ElemPointer == referenceParam.ElemPointer
            && param.ValuePointerDepth() == referenceParam.ValuePointerDepth()
            && param.PointeeConstMask() == referenceParam.PointeeConstMask())
            return true;
    }
    return false;
}

LLVM_ATTRIBUTE_NOINLINE static bool CxxPointerReferenceValueMix(
    const std::vector<LLVMBackend::NamedVariable>& arguments,
    const LLVMBackend::FunctionSymbol& x, const LLVMBackend::FunctionSymbol& y)
{
    const size_t offset = x.IsMethod && x.Parameters.size() == arguments.size() + 1 ? 1 : 0;
    for (size_t k = offset; k < x.Parameters.size() && k < y.Parameters.size(); ++k)
    {
        const auto& xp = x.Parameters[k];
        const auto& yp = y.Parameters[k];
        const bool xRef = xp.IsCxxRefToPointer || xp.IsAlias;
        const bool yRef = yp.IsCxxRefToPointer || yp.IsAlias;
        if (xRef == yRef || !xp.Pointer || !yp.Pointer
            || xp.IsArrayView || yp.IsArrayView)
            continue;
        const size_t argIndex = k - offset;
        // nullptr converts to any pointer type by the same conversion, so pointees need not match.
        const bool nullRvalue = argIndex < arguments.size()
            && LLVMBackend::IsCxxNullTypedArgument(arguments[argIndex]);
        if (!nullRvalue && (xp.TypeName != yp.TypeName || xp.ElemPointer != yp.ElemPointer
            || xp.ValuePointerDepth() != yp.ValuePointerDepth()
            || xp.PointeeConstMask() != yp.PointeeConstMask()))
            continue;
        const bool xConstPointerReference = xRef
            && (xp.CxxConstRef() || xp.IsConstObject());
        const bool yConstPointerReference = yRef
            && (yp.CxxConstRef() || yp.IsConstObject());
        const bool constPointerReference = xConstPointerReference || yConstPointerReference;
        if (argIndex < arguments.size() && constPointerReference)
            return true;
        if (argIndex < arguments.size() && arguments[argIndex].TypeAndValue.Pointer
            && arguments[argIndex].Storage != nullptr && !arguments[argIndex].IsRvalue)
            return true;
    }
    return false;
}

static bool CxxParamIsConstPointerReference(const std::string& spelling,
                                             const LLVMBackend::TypeAndValue& param)
{
    if (spelling.empty()) return param.CxxConstRef();
    if (CxxParamIsConstRefToPointer(spelling)) return true;
    const size_t close = spelling.find(")[");
    if (close != std::string::npos)
    {
        const size_t open = spelling.rfind('(', close);
        if (open != std::string::npos)
        {
            const std::string group = spelling.substr(open + 1, close - open - 1);
            if (group.find('*') != std::string::npos && group.find('&') != std::string::npos
                && group.find("const") != std::string::npos)
                return true;
        }
    }
    return spelling.find('*') == std::string::npos
        && CxxParamIsConstLvalueReference(spelling);
}

// A C++ `T (&)[N]` parameter arrives as a plain pointer; only its spelling tells it apart, and no
// null constant converts to it.
bool LLVMBackend::CxxArrayReferenceSpelling(const FunctionSymbol& candidate, size_t index) const
{
    if (!candidate.IsCxx) return false;
    const std::string spelled = CxxReferenceParameterSpelling(candidate, index);
    // The declarator group before the bounds decides: `(&)` / `(&&)` is an array reference,
    // `(* const&)` a reference to an array POINTER (which a null constant does bind).
    const size_t close = spelled.find(")[");
    if (close == std::string::npos) return false;
    const size_t open = spelled.rfind('(', close);
    if (open == std::string::npos) return false;
    const std::string group = spelled.substr(open + 1, close - open - 1);
    return group.find('&') != std::string::npos && group.find('*') == std::string::npos;
}

static std::optional<uint64_t> FixedCxxArrayReferenceExtent(std::string_view spelling)
{
    const size_t close = spelling.find(")[");
    if (close == std::string_view::npos) return std::nullopt;
    const size_t begin = close + 2;
    const size_t end = spelling.find(']', begin);
    if (end == std::string_view::npos || end == begin) return std::nullopt;
    uint64_t extent = 0;
    const auto [parsed, error] = std::from_chars(spelling.data() + begin,
                                                 spelling.data() + end, extent);
    if (error != std::errc{} || parsed != spelling.data() + end) return std::nullopt;
    return extent;
}

static std::optional<std::vector<uint64_t>> FixedCxxArrayReferenceDimensions(
    std::string_view spelling)
{
    const size_t close = spelling.find(")[");
    if (close == std::string_view::npos) return std::nullopt;
    std::vector<uint64_t> dimensions;
    for (size_t at = close + 1; at < spelling.size(); )
    {
        if (spelling[at] != '[') return std::nullopt;
        const size_t end = spelling.find(']', at + 1);
        if (end == std::string_view::npos || end == at + 1) return std::nullopt;
        uint64_t extent = 0;
        const auto [parsed, error] = std::from_chars(spelling.data() + at + 1,
                                                     spelling.data() + end, extent);
        if (error != std::errc{} || parsed != spelling.data() + end) return std::nullopt;
        dimensions.push_back(extent);
        at = end + 1;
    }
    return dimensions.empty() ? std::nullopt
                              : std::optional<std::vector<uint64_t>>(std::move(dimensions));
}

/*
 * A string literal at `const char (&)[N]` beside a reference of another shape (`const char *const &`):
 * identity vs array-to-pointer, an lvalue transformation [over.ics.rank] 3.2.1 ignores, so the two
 * tie (clang: ambiguous). Every reference / by-value mixed position must be such a literal.
 * `offset` is the index of the first parameter that receives arguments[0].
 */
bool LLVMBackend::CxxLiteralArrayReferenceMix(const std::vector<NamedVariable>& arguments,
                                              const FunctionSymbol& x, const FunctionSymbol& y,
                                              size_t offset) const
{
    bool any = false;
    for (size_t k = offset; k < x.Parameters.size() && k < y.Parameters.size(); ++k)
    {
        const bool mixed = (x.Parameters[k].IsAlias || x.Parameters[k].IsRvalueRef)
            != (y.Parameters[k].IsAlias || y.Parameters[k].IsRvalueRef);
        if (!mixed) continue;
        const size_t argIndex = k - offset;
        if (argIndex >= arguments.size() || !arguments[argIndex].IsStringLiteral
            || CxxArrayReferenceSpelling(x, k) == CxxArrayReferenceSpelling(y, k))
            return false;
        any = true;
    }
    return any;
}


// The bound of a C++ pointer-to-array parameter `T (*)[N]` (any reference or cv spelling); 0 when
// the spelling is not a pointer-to-array.
static uint64_t CxxPointerToArrayBound(std::string_view spelling)
{
    const size_t close = spelling.find(")[");
    if (close == std::string_view::npos) return 0;
    const size_t open = spelling.rfind('(', close);
    if (open == std::string_view::npos
        || spelling.substr(open + 1, close - open - 1).find('*') == std::string_view::npos)
        return 0;
    return FixedCxxArrayReferenceExtent(spelling).value_or(0);
}

bool LLVMBackend::IsNullPointerConstantArgument(const NamedVariable& arg, bool cxx) const
{
    if (cxx)
    {
        static const std::set<std::string> kZeroIdentities = { "int", "u32", "long", "ulong", "i64", "u64" };
        const auto& tv = arg.TypeAndValue;
        const std::string sourceType = !tv.TypeName.empty() ? tv.TypeName : arg.InferSourceTypeName;
        if (tv.IsScopedEnum || !tv.EnumBacking.empty() || !ResolveEnumTypeName(sourceType).empty())
            return false;
        // `move ZERO` is a new value (std::move of a literal is an xvalue), never a null constant.
        if (arg.IsExplicitMove) return false;
        /*
         * Identity is the provenance flags alone: ParseIdentifier sets them on the macro's own
         * name, parens and named arguments carry them, every operator / cast / move clears them.
         * Storage cannot tell `Z0` from `Z0++` or `(move Z0)`, which keep the global as Storage.
         */
        const bool isMacro = arg.IsCxxMacroGlobal;
        const bool isNullMacro = arg.IsCxxNullIntegerMacro;
        llvm::Value* macroStorage = arg.Storage;
        if (isMacro)
        {
            // The value must still BE the macro: its literal, or a load of its backing global.
            auto isZeroMacroGlobal = [&](llvm::Value* value) {
                auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(value);
                return global != nullptr && cxxZeroIntegerMacroNames_.count(global->getName().str()) != 0;
            };
            auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary);
            auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
            const bool macroValue = (constant != nullptr && constant->isZero())
                || (load != nullptr && isZeroMacroGlobal(load->getPointerOperand()))
                || (arg.Primary == nullptr && isZeroMacroGlobal(macroStorage));
            return isNullMacro && macroValue;
        }
        if (arg.LiteralSigned || kZeroIdentities.count(arg.LiteralIdentity) == 0) return false;
    }
    else if (arg.IsCxxMacroGlobal)
    {
        if (!arg.IsCxxNullIntegerMacro || arg.IsExplicitMove) return false;
        auto isZeroMacroGlobal = [&](llvm::Value* value) {
            auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(value);
            return global != nullptr
                && cxxZeroIntegerMacroNames_.count(global->getName().str()) != 0;
        };
        auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary);
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary);
        return (constant != nullptr && constant->isZero())
            || (load != nullptr && isZeroMacroGlobal(load->getPointerOperand()))
            || (arg.Primary == nullptr && isZeroMacroGlobal(arg.Storage));
    }
    else if (arg.LiteralIdentity != "int")
        return false;
    auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary);
    return constant != nullptr && constant->isZero();
}

// An expression of the null type: a bare `nullptr`, a `?:` of nullptr arms, `auto v = nullptr`.
// It has no CFlat type and no pointer declarator, yet a pointer value.
static bool IsNullptrLiteralArgument(const LLVMBackend::NamedVariable& arg)
{
    return !arg.TypeAndValue.Pointer && arg.TypeAndValue.TypeName.empty()
        && arg.Primary != nullptr && arg.Primary->getType()->isPointerTy();
}

static bool CxxSpellingIsNullptrT(std::string spelled);

static bool CxxSpellingHasPointerTarget(const std::string& spelling)
{
    if (CxxSpellingIsNullptrT(spelling)) return true;
    const size_t star = spelling.find('*');
    const size_t amp = spelling.find('&');
    return star != std::string::npos && (amp == std::string::npos || star < amp);
}

/*
 * T85: one normalization for every call-matching use of the pointee predicate. Both sides are
 * judged as the pointer they refer to: a C++ reference parameter (`T* const&`, `T*&`, `T*&&`) and
 * a reference-returning argument (`int*& f()`) lose their reference flags, an argument that keeps
 * its pointee only in InferSourceTypeName (call and operator operands) gets it back. A reference
 * to a non-pointer (`const bool&`) binds the pointer-to-scalar conversion and is never judged.
 */
// The pointer value an argument passes: its value, or the storage of a fixed array that decays.
llvm::Value* LLVMBackend::ArgumentPointerValue(const NamedVariable& arg) const
{
    llvm::Value* passed = arg.Primary;
    if ((passed == nullptr || !passed->getType()->isPointerTy()) && arg.Storage != nullptr
        && arg.TypeAndValue.ConstArraySize > 0 && !arg.TypeAndValue.Pointer)
        passed = arg.Storage;
    return passed;
}

bool LLVMBackend::IsUnrelatedPointeeArgument(const NamedVariable& arg,
                                             const FunctionSymbol& candidate, size_t index) const
{
    TypeAndValue from;
    TypeAndValue to;
    return UnrelatedPointeePair(arg, candidate, index, from, to);
}

bool LLVMBackend::UnrelatedPointeePair(const NamedVariable& arg, const FunctionSymbol& candidate,
                                       size_t index, TypeAndValue& from, TypeAndValue& to) const
{
    if (index >= candidate.Parameters.size()) return false;
    from = RowAsFixedArray(arg.HasOriginalArgumentType ? arg.OriginalArgumentType : arg.TypeAndValue);
    if ((from.Pointer || from.ConstArraySize > 0) && from.TypeName.empty()
        && !arg.InferSourceTypeName.empty())
        from.TypeName = arg.InferSourceTypeName;
    // A plain "..." argument is a char array: its decayed pointer is char* whatever the lowered
    // type says. Only the literal's own text counts, not a variable initialized from one.
    const bool stringLiteral = arg.IsStringLiteral;
    if (stringLiteral)
    {
        from.Pointer = true;
        from.TypeName = "char";
        from.ElemPointer = false;
        from.PointerDepth = 1;
        from.IsArrayView = false;
        from.ConstArraySize = 0;
        from.ConstInnerDimensions.clear();
    }
    // A reference-returning call is already stored at the referred pointer's depth.
    if (from.IsCxxRefToPointer)
    {
        from.DropCxxRef();
        from.IsCxxRefToPointer = false;
        from.IsRvalueRef = false;
    }
    to = candidate.Parameters[index];
    if (candidate.IsCxx && IsCxxReferenceParameter(candidate, index))
    {
        if (!CxxSpellingHasPointerTarget(CxxReferenceParameterSpelling(candidate, index)))
            return false;
        to.DropCxxRef();
        // `T*&&` carries the reference as its second level; a flagged `T**&&` is at referent depth.
        if (to.IsRvalueRef && to.ElemPointer && !to.IsCxxRefToPointer)
        {
            to.ElemPointer = false;
            to.PointerDepth = 1;
        }
        to.IsRvalueRef = false;
        to.IsCxxRefToPointer = false;
    }
    if (IsImplicitIntegerPointeePointerConversion(from, to, /*includeDepthMismatch*/ false))
        return true;
    if (IsFixedArrayPointerDepthMismatch(from, to)) return true;
    // A `D[2][2]` decays to a row pointer: no other C++ class pointer parameter takes it.
    if (IsCxxMultiDimArrayClassPointerConversion(to, from)) return true;
    // Native callees take the store rule's struct pointee arm; C++ callees its C++ record arms.
    if (from.IsSimd || to.IsSimd
        || !IsImplicitUnrelatedStructPointeeConversion(from, to, candidate.IsCxx))
        return false;
    // A C++ record arm needs one proven source pointee: an original type that disagrees with
    // the lowered one (a `?:` of literals typed for a converting ctor) proves nothing.
    if (arg.HasOriginalArgumentType && !arg.IsStringLiteral && !arg.TypeAndValue.TypeName.empty()
        && arg.TypeAndValue.TypeName != arg.OriginalArgumentType.TypeName
        && IsImplicitUnrelatedStructPointeeConversion(from, to, true))
        return false;
    from = DecayedPointeeSource(from, to);
    return true;
}

// T85: some C++ candidate of an operator set is not viable for `arg` at `index` by its pointee, so
// an operator template beside it must be ranked by clang (an empty receiver matches any first type).
bool LLVMBackend::CxxOperatorDropsUnrelatedPointee(const std::string& lookupName,
                                                   const NamedVariable& arg, size_t index,
                                                   const std::string& receiverType) const
{
    auto it = functionTable.find(lookupName);
    if (it == functionTable.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(), [&](const FunctionSymbol& candidate) {
        return candidate.IsCxx && candidate.Parameters.size() == 2
            && (receiverType.empty() || candidate.Parameters[0].TypeName == receiverType)
            && IsUnrelatedPointeeArgument(arg, candidate, index);
    });
}

// A null pointer conversion can bind a reference only when the referent itself is a pointer
// (or nullptr_t), and the reference can bind the resulting pointer prvalue.
static bool CxxReferenceAllowsNullPointerConversion(const LLVMBackend::TypeAndValue& param,
                                                    const std::string& spelling)
{
    const size_t amp = spelling.find('&');
    if (amp == std::string::npos)
        return !param.IsAlias && !param.IsRvalueRef;
    if (CxxSpellingIsNullptrT(spelling)) return true;
    const size_t open = spelling.rfind('(', amp);
    const std::string declarator = open == std::string::npos
        ? spelling.substr(0, amp) : spelling.substr(open + 1, amp - open - 1);
    const size_t star = declarator.find('*');
    if (star == std::string::npos)
        return param.IsInteger() != -1 || param.TypeName == "bool"
            || param.TypeName == "float" || param.TypeName == "double";
    const bool constPointer = declarator.find("const", star + 1) != std::string::npos;
    const bool rvalueReference = amp + 1 < spelling.size() && spelling[amp + 1] == '&';
    return constPointer || rvalueReference;
}

// `std::nullptr_t` / `decltype(nullptr)` with any cv and reference decoration.
static bool CxxSpellingIsNullptrT(std::string spelled)
{
    if (spelled.empty()) return false;
    std::erase_if(spelled, [](unsigned char c) { return std::isspace(c) != 0; });
    while (spelled.ends_with('&')) spelled.pop_back();
    for (bool again = true; again;)
    {
        again = false;
        for (std::string_view w : { "const", "volatile" })
        {
            if (spelled.starts_with(w)) { spelled.erase(0, w.size()); again = true; }
            if (spelled.ends_with(w)) { spelled.resize(spelled.size() - w.size()); again = true; }
        }
    }
    if (spelled.starts_with("::")) spelled.erase(0, 2);
    return spelled == "std::nullptr_t" || spelled == "nullptr_t" || spelled == "decltype(nullptr)"
        || spelled == "std::__1::nullptr_t";
}

// CFlat spells an lvalue reference argument as `&value`; that address is the referred object,
// not a pointer value being converted to the reference's scalar type.
static bool IsCxxAddressOfObjectArgument(const LLVMBackend::NamedVariable& arg)
{
    if (!arg.TypeAndValue.Pointer || arg.TypeAndValue.PointerDepth != 0
        || arg.TypeAndValue.ElemPointer || arg.TypeAndValue.IsArrayView)
        return false;
    return llvm::isa_and_nonnull<llvm::AllocaInst>(arg.Primary)
        || llvm::isa_and_nonnull<llvm::GEPOperator>(arg.Primary)
        || llvm::isa_and_nonnull<llvm::GlobalVariable>(arg.Primary);
}

static bool IsCxxAddressOfReferent(const LLVMBackend::NamedVariable& arg,
                                   const std::string& referent)
{
    return IsCxxAddressOfObjectArgument(arg)
        && (arg.TypeAndValue.TypeName == referent || arg.InferSourceTypeName == referent);
}

// Imported object-like macros are C++ prvalues even though CFlat retains their backing global.
static bool IsCxxNonNullMacroRvalue(const LLVMBackend::NamedVariable& arg)
{
    return arg.IsCxxMacroGlobal && !arg.IsCxxNullIntegerMacro
        && !arg.TypeAndValue.Pointer && !arg.TypeAndValue.ElemPointer;
}

// A declared signature in CFlat spelling, e.g. "int(char*, ...)". Spells each type the way the
// "no overload matches" candidate list does (SpellType, PointerStars as the fallback), so `const`
// and the calling convention are not shown - neither can be why two signatures conflict.
std::string LLVMBackend::SpellDeclaredSignature(const TypeAndValue& returnType,
                                               const std::vector<TypeAndValue>& parameters,
                                               bool varargs) const
{
        auto spell = [&](const TypeAndValue& tv) {
            std::string result = SpellType(*this, tv);
            if (result.empty()) result = tv.TypeName + PointerStars(tv);
            return result;
        };

        std::string signature = spell(returnType) + "(";
        for (size_t i = 0; i < parameters.size(); i++)
        {
            if (i > 0) signature += ", ";
            if (parameters[i].IsMove) signature += "move ";
            signature += spell(parameters[i]);
        }
        if (varargs) signature += parameters.empty() ? "..." : ", ...";
        return signature + ")";
    }

// Bit width of a floating parameter / argument by its C++ spelling, or -1.
static int FloatingBitsOfName(const std::string& name)
{
        if (name == "float") return 32;
        if (name == "double") return 64;
        // Ranked after double; it lowers at double's width (only the order matters).
        if (name == "longdouble") return 80;
        return -1;
}

int LLVMBackend::CallArgumentIntegerBits(const NamedVariable& arg) const
{
        if (arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer) return -1;
        const std::string& name = arg.TypeAndValue.TypeName;
        // An enum's backing type is its width (native and C++ alike); bool is one bit.
        if (auto it = enumBackingTypes.find(name); it != enumBackingTypes.end())
        {
            TypeAndValue backing;
            backing.TypeName = it->second;
            return backing.TypeName == "bool" ? 1 : backing.IsInteger();
        }
        if (name == "bool") return 1;
        // An unscoped enum without a backing type promotes through int.
        if (!name.empty() && !ResolveEnumTypeName(name).empty())
            return IsScopedEnumTypeName(name) ? -1 : 32;
        const int bits = arg.TypeAndValue.IsInteger();
        if (bits != -1) return bits;
        // An unnamed primitive argument carries its width only in the lowered type.
        if (name.empty() && arg.BaseType && arg.BaseType->isIntegerTy())
            return arg.BaseType->isIntegerTy(1) ? 1 : (int)arg.BaseType->getIntegerBitWidth();
        return -1;
}

LLVMBackend::TypeAndValue LLVMBackend::ScalarArgumentReferent(const TypeAndValue& param)
{
        // A C++ scalar reference is the pointer-shaped alias; its referent is the value it binds.
        if (!param.Pointer || param.ElemPointer || param.IsCxxRefToPointer
            || !(param.IsAlias || param.IsRvalueRef) || param.IsFunctionPointer
            || param.IsInterface || param.IsArrayView)
            return param;
        TypeAndValue referent = param;
        referent.DropCxxRef();
        referent.Pointer = false;
        referent.IsAlias = false;
        referent.IsRvalueRef = false;
        referent.PointerDepth = 0;
        return referent;
}

/*
 * Narrow width of one arithmetic operand, decided from its TYPE before the usual conversions
 * (C 6.3.1.1; r3 ruling): an i1/i8/i16 value is its own width, an unnamed literal adopts a width when
 * its value fits 8 or 16 bits (master's literal ladder, `u8 * 1000` is 16), and a marked result keeps
 * its mark. An operand with a spelled type (`(int)x`, a named int) is never a literal. 0 = not narrow.
 */
unsigned LLVMBackend::ArithOperandNarrowWidth(llvm::Value* value, bool namedType, unsigned mark)
{
        if (mark != 0) return mark;
        if (value == nullptr || !value->getType()->isIntegerTy()) return 0;
        const unsigned bits = value->getType()->getIntegerBitWidth();
        if (bits == 1 || bits == 8 || bits == 16) return bits;
        auto* literal = llvm::dyn_cast<llvm::ConstantInt>(value);
        if (bits != 32 || namedType || literal == nullptr) return 0;
        const int64_t number = literal->getSExtValue();
        if (number >= -128 && number <= 255) return 8;
        if (number >= -32768 && number <= 65535) return 16;
        return 0;
}

unsigned LLVMBackend::ArithResultNarrowWidth(const TypedValue& lhs, const TypedValue& rhs)
{
        const unsigned lhsWidth = ArithOperandNarrowWidth(lhs);
        const unsigned rhsWidth = ArithOperandNarrowWidth(rhs);
        const bool runtime = (lhs.value != nullptr && !llvm::isa<llvm::Constant>(lhs.value))
            || (rhs.value != nullptr && !llvm::isa<llvm::Constant>(rhs.value));
        return lhsWidth != 0 && rhsWidth != 0 && runtime ? std::max(lhsWidth, rhsWidth) : 0;
}

// The C++ operator RHS floating operand is a float (not a double/long double): an unsuffixed
// literal, a declared float, or a built-in arithmetic result identity decides.
static bool CxxFloatOperandIsFloat(const LLVMBackend::NamedVariable& arg)
{
        if (!arg.LiteralIdentity.empty()) return arg.LiteralIdentity == "float";
        if (!arg.CxxArithIdentity.empty()) return arg.CxxArithIdentity == "float";
        if (!arg.TypeAndValue.TypeName.empty()) return arg.TypeAndValue.TypeName == "float";
        return arg.BaseType != nullptr && arg.BaseType->isFloatTy();
}

// C++ floating-to-scalar conversion of a binary operator's RHS (CxxOperatorFloatToInteger): a
// Conversion-rank standard conversion to an integer, bool or float parameter ([conv.fpint],
// [conv.bool], [conv.double]). Other targets and float-to-float exact binds are not this rule.
static bool CxxOperatorFloatRuleAccepts(const LLVMBackend::NamedVariable& arg,
                                        const LLVMBackend::TypeAndValue& target)
{
        if (!arg.CxxOperatorFloatToInteger || arg.BaseType == nullptr || !arg.BaseType->isFloatingPointTy()
            || arg.TypeAndValue.Pointer || target.Pointer || target.ElemPointer)
            return false;
        if (target.TypeName == "bool") return true;
        if (target.IsInteger() != -1) return true;
        return target.TypeName == "float" && !CxxFloatOperandIsFloat(arg);
}

// The value a C++ binary operator's floating RHS becomes for a parameter the rule admits: bool
// is a truth test, float a truncation, an integer a truncation toward zero. A `const T&` scalar
// converts to its referent so the temporary it binds stores exactly.
llvm::Value* LLVMBackend::ConvertCxxOperatorFloatOperand(llvm::Value* value, const NamedVariable& arg,
                                                         const TypeAndValue& param)
{
        if (value == nullptr || !value->getType()->isFloatingPointTy() || param.Pointer || param.ElemPointer
            || param.IsRvalueRef || (param.IsAlias && !param.CxxConstRef()))
            return value;
        const TypeAndValue target = param.IsAlias ? ScalarArgumentReferent(param) : param;
        if (!CxxOperatorFloatRuleAccepts(arg, target)) return value;
        llvm::Type* targetType = GetType(target);
        if (target.TypeName == "bool")
            return builder->CreateZExt(
                builder->CreateFCmpUNE(value, llvm::ConstantFP::get(value->getType(), 0.0)), targetType);
        if (target.TypeName == "float")
            return builder->CreateFPTrunc(value, targetType);
        return target.IsUnsignedInteger() != -1
            ? builder->CreateFPToUI(value, targetType)
            : builder->CreateFPToSI(value, targetType);
}

// An unnamed-enum enumerator (a constant macro naming one shares its global): CFlat holds it as
// int, so C++ overloads and templates are told its enum type. Lvalues keep master's int handling.
bool LLVMBackend::IsUnnamedEnumValue(const NamedVariable& arg) const
{
        if (arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer) return false;
        return CxxUnnamedEnumExpression(arg.Storage) != nullptr;
}

// A constant macro whose clang-evaluated value is an unnamed-enum enumerator (by its macro entry).
bool LLVMBackend::IsUnnamedEnumMacro(const NamedVariable& arg) const
{
        return arg.IsCxxMacroGlobal && arg.Storage != nullptr
            && cxxUnnamedEnumMacros_.count(arg.Storage->getName().str()) != 0;
}

bool LLVMBackend::HasUnnamedEnumMacroArgument(const std::vector<NamedVariable>& arguments) const
{
        // Keyed on the macro global's name: a template path may not carry IsCxxMacroGlobal.
        return std::any_of(arguments.begin(), arguments.end(), [&](const NamedVariable& arg) {
                auto* gv = llvm::dyn_cast_or_null<llvm::GlobalVariable>(arg.Storage);
                return gv != nullptr && cxxUnnamedEnumMacros_.count(gv->getName().str()) != 0;
        });
}

std::string LLVMBackend::CxxUnnamedEnumValueSpelling(const NamedVariable& arg) const
{
        if (!IsUnnamedEnumValue(arg)) return {};
        return "decltype(" + *CxxUnnamedEnumExpression(arg.Storage) + ")";
}

/*
 * The one scalar conversion table (ruling 2026-09-04 + 2026-10-09). Native calls refuse exactly
 * Narrow and EnumMismatch; C++ calls also take Widen (to a by-value or const-reference floating or
 * integer parameter). `param` is the referent for a reference parameter (ScalarArgumentReferent).
 */
LLVMBackend::ScalarArgConversion LLVMBackend::ClassifyScalarArgConversion(
        const NamedVariable& arg, const TypeAndValue& param) const
{
        if (arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer || param.Pointer || param.ElemPointer)
            return ScalarArgConversion::NotScalar;
        // Enum identity: an unscoped enum converts to no other enum type, scoped one included.
        std::string argEnum = arg.TypeAndValue.IsScopedEnum ? std::string()
            : ResolveEnumTypeName(arg.TypeAndValue.TypeName);
        if (argEnum.empty() && arg.CxxArithIdentity.empty())
            argEnum = ResolveEnumTypeName(arg.InferSourceTypeName);
        const std::string paramEnum = ResolveEnumTypeName(param.TypeName);
        if (!argEnum.empty() && !IsScopedEnumTypeName(argEnum) && !paramEnum.empty())
            return argEnum == paramEnum ? ScalarArgConversion::Exact : ScalarArgConversion::EnumMismatch;

        TypeAndValue paramType = param;
        if (auto it = enumBackingTypes.find(param.TypeName); it != enumBackingTypes.end())
            paramType.TypeName = it->second;
        const bool paramBool = paramType.TypeName == "bool";
        const int paramBits = paramType.IsInteger();
        const int paramFloat = FloatingBitsOfName(paramType.TypeName);

        const int argBits = CallArgumentIntegerBits(arg);
        if (argBits != -1)
        {
            // Integer -> bool is the one legal narrowing at a call.
            if (paramBool) return argBits == 1 ? ScalarArgConversion::Exact : ScalarArgConversion::Widen;
            if (paramBits != -1)
            {
                if (argBits > paramBits)
                {
                    const unsigned promoted = arg.ArithNarrowWidth;
                    return promoted != 0 && promoted <= (unsigned)paramBits
                        ? ScalarArgConversion::PromotedNarrow : ScalarArgConversion::Narrow;
                }
                return argBits == paramBits ? ScalarArgConversion::Exact : ScalarArgConversion::Widen;
            }
            if (paramFloat != -1)
                return argBits <= paramFloat ? ScalarArgConversion::Widen : ScalarArgConversion::Narrow;
            return ScalarArgConversion::NotScalar;
        }

        // A floating argument. An unsuffixed literal (no TypeName) is a C++ double even where it
        // lowers as a float, and native accepts it for a float parameter.
        const int namedFloat = FloatingBitsOfName(arg.TypeAndValue.TypeName);
        const bool literal = arg.TypeAndValue.TypeName.empty() && arg.BaseType
            && arg.BaseType->isFloatingPointTy();
        if (namedFloat == -1 && !literal) return ScalarArgConversion::NotScalar;
        // A long double value lowers as double; its identity is the l/L literal, the built-in
        // arithmetic result type (`0.25l + 1.0f`), or the declared type.
        const bool longDouble = namedFloat == -1 && arg.BaseType->isDoubleTy()
            && (arg.LiteralIdentity == "longdouble"
                || (arg.LiteralIdentity.empty() && (arg.CxxArithIdentity == "longdouble"
                    || (arg.CxxArithIdentity.empty() && arg.InferSourceTypeName == "longdouble"))));
        const int argFloat = namedFloat != -1 ? namedFloat
            : longDouble ? FloatingBitsOfName("longdouble")
            : (arg.LiteralIdentity == "double" || arg.BaseType->isDoubleTy() ? 64 : 32);
        if (paramBool || paramBits != -1) return ScalarArgConversion::Narrow;
        if (paramFloat == -1) return ScalarArgConversion::NotScalar;
        if (argFloat == paramFloat) return ScalarArgConversion::Exact;
        if (argFloat < paramFloat) return ScalarArgConversion::Widen;
        // long double -> double is a conversion, not exact, but loses nothing at CFlat's width.
        if (argFloat == FloatingBitsOfName("longdouble") && paramFloat == 64) return ScalarArgConversion::Widen;
        return literal ? ScalarArgConversion::Exact : ScalarArgConversion::Narrow;
}

// The CFlat scalar name a C++ parameter spelling denotes ("const unsigned short &" -> "short"),
// or empty when the spelling is dependent, a class, or otherwise not a scalar.
static std::string CxxScalarNameOfSpelling(const std::string& spelling)
{
        std::string key;
        std::string word;
        for (const char c : spelling + " ")
        {
            if (c != ' ' && c != '&' && c != '\t')
            {
                word += c;
                continue;
            }
            if (!word.empty() && word != "const" && word != "volatile")
                key += (key.empty() ? "" : " ") + word;
            word.clear();
        }
        if (key == "bool" || key == "float" || key == "double") return key;
        if (key == "char" || key == "signed char" || key == "unsigned char") return "char";
        if (key == "short" || key == "short int" || key == "signed short" || key == "signed short int"
            || key == "unsigned short" || key == "unsigned short int") return "short";
        if (key == "int" || key == "signed" || key == "signed int" || key == "unsigned"
            || key == "unsigned int") return "int";
        if (key == "long" || key == "long int" || key == "signed long" || key == "signed long int"
            || key == "unsigned long" || key == "unsigned long int") return "long";
        if (key == "long long" || key == "long long int" || key == "signed long long"
            || key == "unsigned long long" || key == "unsigned long long int") return "i64";
        return std::string();
}

/*
 * True when every viable constructor of the class refuses an argument by the scalar table, so the
 * call has no table-accepted candidate. Viability is the arity, the defaults the call leaves
 * unfilled, and the pointer shape. A template is judged by its spelled parameters: a '*' parameter
 * takes a pointer or a null constant, and a concrete scalar spelling is classified. Clang still selects the
 * overload; this decides only whether CFlat refuses first.
 */
bool LLVMBackend::CxxCtorSetRequiresNarrowing(const std::string& typeName,
                                              const std::vector<NamedVariable>* argVars) const
{
        if (argVars == nullptr || argVars->empty()) return false;
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr) return false;
        const auto isPointerArg = [](const NamedVariable& arg) {
            return arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer || arg.IsStringLiteral;
        };
        bool sawCandidate = false;
        for (const CxxClassInfo::Structor& ctor : info->constructors)
        {
            if (ctor.isDeleted || ctor.params.empty() || ctor.isCopyCtor || ctor.isMoveCtor) continue;
            const size_t paramCount = ctor.params.size() - 1;
            if (argVars->size() > paramCount) continue;
            bool viable = true;
            for (size_t i = argVars->size(); i < paramCount; ++i)
                if (i + 1 >= ctor.defaultArgs.size() || ctor.defaultArgs[i + 1].kind.empty())
                    viable = false;
            // A pointer parameter takes a pointer or a null pointer constant; a scalar takes a scalar.
            for (size_t i = 0; viable && i < argVars->size(); ++i)
            {
                const bool pointerParam = ScalarArgumentReferent(ctor.params[i + 1]).Pointer;
                viable = pointerParam == isPointerArg((*argVars)[i])
                    || (pointerParam && IsNullPointerConstantArgument((*argVars)[i], true));
            }
            if (!viable) continue;
            bool refused = false;
            for (size_t i = 0; i < argVars->size() && !refused; ++i)
            {
                // An integer null constant bound to a scalar reference is the zero of its referent in any
                // width: it does not narrow (clang binds `int&&` to `0UL`).
                const TypeAndValue referent = ScalarArgumentReferent(ctor.params[i + 1]);
                if (ctor.params[i + 1].Pointer && !referent.Pointer && referent.IsInteger() != -1
                    && IsNullPointerConstantArgument((*argVars)[i], true))
                    continue;
                const ScalarArgConversion conv = ClassifyScalarArgConversion((*argVars)[i], referent);
                refused = conv == ScalarArgConversion::Narrow || conv == ScalarArgConversion::EnumMismatch;
            }
            if (!refused) return false;
            sawCandidate = true;
        }
        // A constructor template is not in the listed set. It is viable when its arity fits and its
        // '*' parameters meet pointers or null constants; a concrete scalar must not narrow.
        const auto record = cxxRecordEntries_.find(typeName);
        if (record != cxxRecordEntries_.end())
            for (const cflat_cinterop::RawCxxCtorTemplate& ct : record->second.ctorTemplates)
            {
                const size_t n = ct.paramTypes.size();
                if (ct.isDeleted || (argVars->size() > n && !ct.variadic)) continue;
                bool viable = true;
                for (size_t i = argVars->size(); viable && i < n; ++i)
                    viable = i < ct.defaulted.size() && ct.defaulted[i] != 0;
                for (size_t i = 0; viable && i < argVars->size() && i < n; ++i)
                    viable = ct.paramTypes[i].find('*') == std::string::npos || isPointerArg((*argVars)[i])
                        || IsNullPointerConstantArgument((*argVars)[i], true);
                if (!viable) continue;
                bool refused = false;
                for (size_t i = 0; !refused && i < argVars->size() && i < n; ++i)
                {
                    const std::string scalar = CxxScalarNameOfSpelling(ct.paramTypes[i]);
                    if (scalar.empty()) continue;
                    TypeAndValue spelled;
                    spelled.TypeName = scalar;
                    const ScalarArgConversion conv = ClassifyScalarArgConversion((*argVars)[i], spelled);
                    refused = conv == ScalarArgConversion::Narrow || conv == ScalarArgConversion::EnumMismatch;
                }
                if (!refused) return false;
                sawCandidate = true;
            }
        return sawCandidate;
}

/*
 * CTORVIAB: a class with constructor templates. The listed ranking cannot see a template's deduction
 * or constraints (T78 r2: a constrained-away template beside `short`; r4: a null constant that cannot
 * deduce `T *`), so the constructor clang SELECTS is read back from its variadic wrapper: the deduced
 * specialization's parameters, each classified by the scalar table. Requested only with a scalar
 * argument present; a refusal by clang leaves the caller's own error.
 */
std::string LLVMBackend::CxxCtorTemplatePickNarrowingError(const std::string& typeName,
                                                           const std::vector<NamedVariable>& argVars)
{
        if (argVars.empty()) return {};
        const auto scalarArgument = [this](const NamedVariable& arg) {
            return !arg.TypeAndValue.Pointer && !arg.TypeAndValue.ElemPointer && !arg.IsStringLiteral
                && !IsCxxRecord(arg.TypeAndValue.TypeName)
                && (CallArgumentIntegerBits(arg) != -1 || arg.TypeAndValue.IsFloatingPoint() != -1
                    || (arg.BaseType != nullptr && arg.BaseType->isFloatingPointTy()));
        };
        if (!std::any_of(argVars.begin(), argVars.end(), scalarArgument)) return {};
        std::string wrapperName;
        std::string error;
        if (!RequestCxxVariadicConstructor(typeName, argVars, wrapperName, error)) return {};
        const auto signatures = cxxFunctionSignatures_.find(wrapperName);
        if (signatures == cxxFunctionSignatures_.end()) return {};
        const std::vector<std::string>* selected = nullptr;
        for (auto signature = signatures->second.rbegin(); signature != signatures->second.rend(); ++signature)
            if (!signature->ctorSelectedParams.empty())
            {
                selected = &signature->ctorSelectedParams;
                break;
            }
        if (selected == nullptr) return {};
        for (size_t i = 0; i < argVars.size() && i < selected->size(); ++i)
        {
            // A pointer, a class or a non-scalar parameter is not the scalar table's to judge.
            const std::string scalar = CxxScalarNameOfSpelling((*selected)[i]);
            if (scalar.empty()) continue;
            TypeAndValue param;
            param.TypeName = scalar;
            const ScalarArgConversion conv = ClassifyScalarArgConversion(argVars[i], param);
            if (conv != ScalarArgConversion::Narrow && conv != ScalarArgConversion::EnumMismatch) continue;
            const std::string from = !argVars[i].TypeAndValue.TypeName.empty()
                ? argVars[i].TypeAndValue.TypeName : argVars[i].LiteralIdentity;
            return std::format("constructor that C++ selects for these arguments narrows argument {} "
                               "from '{}' to '{}' (no implicit narrowing at a call); cast it explicitly",
                               i + 1, from, scalar);
        }
        return {};
}

/*
 * CXXCALL2: a free call whose visible overload set is partial (a by-value sibling was refused) is
 * ranked by clang through its wrapper (CXXCALL3: so is a template beside non-template siblings;
 * CXXCALL4: a lone template, explicit template arguments, a static member). The pick obeys CFlat's call rules as a visible overload would: no implicit scalar narrowing
 * (ruling 2026-09-04), no `move x` into a reference.
 */
std::string LLVMBackend::CxxFreeWrapperPickError(const std::string& functionName,
                                                 const std::string& registeredName,
                                                 const std::vector<NamedVariable>& arguments,
                                                 bool templateRoute, const std::string& templateOwner,
                                                 const std::string& templateMember,
                                                 size_t explicitTemplateArgCount) const
{
        std::vector<std::string> linkages;
        if (!templateRoute && !lastCxxFreeWrapperLinkage_.empty())
            linkages.push_back(lastCxxFreeWrapperLinkage_);
        if (auto symbols = functionTable.find(registeredName); symbols != functionTable.end())
            for (const auto& symbol : symbols->second)
                if (symbol.External && !symbol.UniqueName.empty()) linkages.push_back(symbol.UniqueName);
        std::vector<std::string> keys = linkages;
        keys.push_back(registeredName);
        keys.push_back(functionName);
        const CSigEntry* wrapperSig = nullptr;
        for (const std::string& key : keys)
            if (auto sigs = cxxFunctionSignatures_.find(key); wrapperSig == nullptr && sigs != cxxFunctionSignatures_.end())
                for (auto sig = sigs->second.rbegin(); sig != sigs->second.rend(); ++sig)
                    if ((!sig->selectedCalleeType.empty() || !sig->selectedStaticCalleeType.empty())
                        && std::find(linkages.begin(), linkages.end(), sig->linkageName) != linkages.end())
                    {
                        wrapperSig = &*sig;
                        break;
                    }
        if (wrapperSig == nullptr || (wrapperSig->isInstanceTemplateWrapper && !templateRoute)) return {};
        // CXXCALL4: a static member pick records its type apart from the direct-call fields.
        std::string fnType = !wrapperSig->selectedCalleeType.empty()
            ? wrapperSig->selectedCalleeType : wrapperSig->selectedStaticCalleeType;
        // An instance member's type keeps its cv/ref qualifiers after the parameter list.
        for (bool stripped = wrapperSig->isInstanceTemplateWrapper; stripped && !fnType.empty() && fnType.back() != ')';)
        {
            stripped = false;
            for (const std::string_view token : { " &&", " &", " const", " volatile" })
                if (fnType.ends_with(token))
                {
                    fnType.resize(fnType.size() - token.size());
                    stripped = true;
                    break;
                }
        }
        size_t open = std::string::npos;
        if (fnType.empty() || fnType.back() != ')') return {};
        for (int depth = 0, i = static_cast<int>(fnType.size()) - 1; i >= 0; --i)
        {
            if (fnType[i] == ')') ++depth;
            else if (fnType[i] == '(' && --depth == 0) { open = static_cast<size_t>(i); break; }
        }
        if (open == std::string::npos) return {};
        const std::string list = fnType.substr(open + 1, fnType.size() - open - 2);
        std::vector<std::string> params;
        if (!list.empty() && list != "void")
        {
            int depth = 0;
            std::string current;
            for (const char c : list)
            {
                if (c == '(' || c == '<' || c == '[') ++depth;
                else if (c == ')' || c == '>' || c == ']') --depth;
                if (c == ',' && depth == 0)
                {
                    params.push_back(current);
                    current.clear();
                    continue;
                }
                current.push_back(c);
            }
            params.push_back(current);
        }
        /*
         * CXXCALL4: clang deduced a template parameter from the argument itself, so a parameter whose
         * declared type names one cannot narrow (CFlat's argument type may be coarser than clang's,
         * `!(l + 1)` is bool). Unknown template or pack: every parameter counts as deduced.
         */
        const bool templatePicked = templateRoute
            && (!wrapperSig->selectedCalleeTemplateArgs.empty() || wrapperSig->selectedStaticCalleeIsTemplate);
        std::vector<bool> deducedParameter(params.size(), false);
        // CXXCALL5: clang's own bits for the picked template; the spelling scan below is the fallback.
        std::vector<std::string> deducedBits;
        if (templatePicked && !wrapperSig->selectedCalleeDeducedParams.empty())
            for (size_t at = 0, comma = 0; comma != std::string::npos; at = comma + 1)
            {
                comma = wrapperSig->selectedCalleeDeducedParams.find(',', at);
                deducedBits.push_back(wrapperSig->selectedCalleeDeducedParams.substr(at, comma - at));
            }
        // CXXCALL6: pack element j of pack k ("Pk/j") is explicit while j < explicitTemplateArgCount - k.
        const auto deducedBit = [&](const std::string& bit) {
            if (bit == "-") return false;
            if (!bit.starts_with("P")) return std::stoul(bit) >= explicitTemplateArgCount;
            const size_t slash = bit.find('/');
            if (slash == std::string::npos || slash == 1) return true;
            const size_t packIndex = std::stoul(bit.substr(1, slash - 1));
            const size_t element = std::stoul(bit.substr(slash + 1));
            return explicitTemplateArgCount <= packIndex || element >= explicitTemplateArgCount - packIndex;
        };
        if (templatePicked && !deducedBits.empty() && deducedBits.size() == params.size())
            for (size_t i = 0; i < params.size(); ++i)
                deducedParameter[i] = deducedBit(deducedBits[i]);
        else if (templatePicked)
        {
            const std::string key = templateOwner.empty() ? functionName
                : ResolveCxxFunctionTemplateName(templateOwner, templateMember);
            auto templates = key.empty() ? cxxFunctionTemplates_.end() : cxxFunctionTemplates_.find(key);
            /*
             * A name inside a nested-name-specifier (`T::type`, `typename id<T>::type`) is a
             * non-deduced context ([temp.deduct.type] 5.1): walk out of the enclosing template-ids
             * and see whether one of them, or the name itself, is followed by `::`.
             */
            const auto qualifierName = [](const std::string& spelling, size_t end) {
                const auto scope = [&](size_t i) {
                    while (i < spelling.size() && spelling[i] == ' ') ++i;
                    return spelling.compare(i, 2, "::") == 0;
                };
                if (scope(end)) return true;
                for (size_t i = end, depth = 0; i < spelling.size(); ++i)
                {
                    if (spelling[i] == '<') ++depth;
                    else if (spelling[i] == '>' && depth > 0) --depth;
                    else if (spelling[i] == '>' && scope(i + 1)) return true;
                }
                return false;
            };
            const auto names = [&qualifierName](const std::string& spelling, const std::string& name) {
                for (size_t at = spelling.find(name); at != std::string::npos; at = spelling.find(name, at + 1))
                {
                    const auto identifier = [&](size_t i) {
                        return i < spelling.size() && (std::isalnum(static_cast<unsigned char>(spelling[i]))
                                                       || spelling[i] == '_');
                    };
                    if ((at == 0 || !identifier(at - 1)) && !identifier(at + name.size())
                        && !qualifierName(spelling, at + name.size()))
                        return true;
                }
                return false;
            };
            // Only the templates clang could have picked: same parameter count, or a pack.
            const auto couldPick = [&](const auto& pattern) {
                return pattern.parameterTypes.size() == params.size()
                    || (pattern.hasParameterPack && pattern.parameterTypes.size() <= params.size() + 1);
            };
            if (templates == cxxFunctionTemplates_.end()
                || std::none_of(templates->second.begin(), templates->second.end(), couldPick))
                deducedParameter.assign(params.size(), true);
            else
                for (const auto& pattern : templates->second)
                    for (size_t i = 0; couldPick(pattern) && i < params.size(); ++i)
                    {
                        if (i >= pattern.parameterTypes.size())
                        {
                            if (pattern.hasParameterPack) deducedParameter[i] = true;
                            continue;
                        }
                        for (size_t k = 0; k < pattern.typeParameterNames.size(); ++k)
                        {
                            const bool pack = k < pattern.templateParameterKinds.size()
                                && pattern.templateParameterKinds[k] == 'P';
                            if ((pack || k >= explicitTemplateArgCount)
                                && names(pattern.parameterTypes[i], pattern.typeParameterNames[k]))
                                deducedParameter[i] = true;
                        }
                    }
        }
        for (size_t i = 0; i < arguments.size() && i < params.size(); ++i)
        {
            const NamedVariable& arg = arguments[i];
            std::string spelling = params[i];
            while (!spelling.empty() && spelling.back() == ' ') spelling.pop_back();
            const bool classValue = !arg.TypeAndValue.Pointer && IsCxxRecord(arg.TypeAndValue.TypeName);
            const bool lvalueReference = spelling.ends_with("&") && !spelling.ends_with("&&");
            if (classValue && arg.IsExplicitMove && lvalueReference)
                return std::format("call to '{}': the C++ overload selected for these arguments takes "
                                   "argument {} by reference ('{}'), so '{}' transfers nothing; drop the 'move'",
                                   functionName, i + 1, spelling.substr(spelling.find_first_not_of(' ')),
                                   arg.CallerName.empty() ? std::string("move") : "move " + arg.CallerName);
            if (classValue || arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer || arg.IsStringLiteral
                || deducedParameter[i])
                continue;
            const std::string scalar = CxxScalarNameOfSpelling(spelling);
            if (scalar.empty()) continue;
            TypeAndValue param;
            param.TypeName = scalar;
            // A loaded variable keeps its declared type only in InferSourceTypeName; without it a
            // `double d` would classify as an unsuffixed literal (exact for float).
            NamedVariable classified = arg;
            if (classified.TypeAndValue.TypeName.empty() && classified.LiteralIdentity.empty()
                && !classified.InferSourceTypeName.empty())
                classified.TypeAndValue.TypeName = classified.InferSourceTypeName;
            const ScalarArgConversion conv = ClassifyScalarArgConversion(classified, param);
            if (conv != ScalarArgConversion::Narrow && conv != ScalarArgConversion::EnumMismatch) continue;
            std::string from = !classified.TypeAndValue.TypeName.empty()
                ? classified.TypeAndValue.TypeName : arg.LiteralIdentity;
            llvm::Type* argType = arg.BaseType != nullptr ? arg.BaseType
                : arg.Primary != nullptr ? arg.Primary->getType() : nullptr;
            if (from.empty() && argType != nullptr)
            {
                llvm::raw_string_ostream os(from);
                argType->print(os);
            }
            return std::format("C++ overload of '{}' selected for these arguments narrows argument {} "
                               "from '{}' to '{}' (no implicit narrowing at a call); cast it explicitly",
                               functionName, i + 1, from, scalar);
        }
        return {};
}

bool LLVMBackend::ArgumentConvertsToBoolParameter(
const NamedVariable& arg, const TypeAndValue& param) const
{
        if (param.Pointer || param.TypeName != "bool") return false;
        if (arg.TypeAndValue.Pointer) return false;

        TypeAndValue argType = arg.TypeAndValue;
        auto it = enumBackingTypes.find(argType.TypeName);
        if (it != enumBackingTypes.end()) argType.TypeName = it->second;
        if (argType.IsInteger() != -1) return true;

        // An unnamed integer argument (a literal, a plain 'int' local) is proved by its lowered
        // type. A pointer or a floating point value is NOT accepted here.
        return argType.TypeName.empty() && arg.BaseType && arg.BaseType->isIntegerTy()
            && !arg.BaseType->isIntegerTy(1);
}

// True when the literal text (outside redundant parentheses) starts with a unary + or -.
bool LLVMBackend::LiteralTextHasSign(std::string_view text)
{
        while (text.size() >= 2 && text.front() == '(' && text.back() == ')')
        {
            text.remove_prefix(1);
            text.remove_suffix(1);
        }
        return !text.empty() && (text.front() == '+' || text.front() == '-');
}

// [lex.icon] ladder rows in C/C++ order. A signed row needs no 'u' suffix; an unsigned row needs a
// 'u' suffix or a non-decimal spelling (decimal never takes an unsigned type). maxLongSuffix caps the
// L count a row can carry (int/uint: none; long/ulong: L; long long/unsigned long long: LL).
enum class LadderWidth { Bits32, LongBits, Bits64 };
struct LadderRow
{
    LLVMBackend::IntegerLiteralRung rung;
    bool isUnsigned;
    int maxLongSuffix;
    LadderWidth width;
};
constexpr LadderRow kIntegerLiteralLadder[] = {
    { LLVMBackend::IntegerLiteralRung::Int,   false, 0, LadderWidth::Bits32 },
    { LLVMBackend::IntegerLiteralRung::UInt,  true,  0, LadderWidth::Bits32 },
    { LLVMBackend::IntegerLiteralRung::Long,  false, 1, LadderWidth::LongBits },
    { LLVMBackend::IntegerLiteralRung::ULong, true,  1, LadderWidth::LongBits },
    { LLVMBackend::IntegerLiteralRung::I64,   false, 2, LadderWidth::Bits64 },
    { LLVMBackend::IntegerLiteralRung::U64,   true,  2, LadderWidth::Bits64 },
};

LLVMBackend::IntegerLiteralRung LLVMBackend::IntegerLiteralLadderPick(uint64_t magnitude, bool nonDecimal,
                                                                     bool unsignedSuffix, int longSuffix)
{
    for (const LadderRow& row : kIntegerLiteralLadder)
    {
        if (row.isUnsigned ? !(unsignedSuffix || nonDecimal) : unsignedSuffix) continue;
        if (longSuffix > row.maxLongSuffix) continue;
        const unsigned bits = row.width == LadderWidth::Bits32 ? 32
            : row.width == LadderWidth::Bits64 ? 64 : static_cast<unsigned>(longBits_);
        const bool holds = row.isUnsigned
            ? (bits >= 64 || magnitude < (uint64_t(1) << bits))
            : magnitude < (uint64_t(1) << (bits - 1));
        if (holds) return row.rung;
    }
    return IntegerLiteralRung::None;
}

// Record C++ identities before literal values lose source spelling and narrow during lowering.
// The quote at `open` must close the literal: `'a'+'b'` ends in a quote but is no char literal.
static bool SingleCharLiteralText(std::string_view text, size_t open)
{
        for (size_t i = open + 1; i < text.size(); ++i)
        {
            if (text[i] == '\\') { ++i; continue; }
            if (text[i] == '\'') return i + 1 == text.size();
        }
        return false;
}

std::string LLVMBackend::LiteralIdentityForOverload(std::string_view text, bool* suffixedInteger)
{
        if (suffixedInteger != nullptr) *suffixedInteger = false;
        while (text.size() >= 2 && text.front() == '(' && text.back() == ')')
        {
            int depth = 0;
            bool enclosesAll = true;
            for (size_t i = 0; i < text.size(); ++i)
            {
                if (text[i] == '(') ++depth;
                else if (text[i] == ')' && --depth == 0 && i + 1 != text.size())
                {
                    enclosesAll = false;
                    break;
                }
            }
            if (!enclosesAll || depth != 0) break;
            text.remove_prefix(1);
            text.remove_suffix(1);
        }
        if (text == "true" || text == "false") return "bool";
        if (text.size() >= 3 && text.back() == '\'')
        {
            if (text.front() == '\'' && SingleCharLiteralText(text, 0)) return "char";
            if (text.size() >= 4 && text[1] == '\'' && SingleCharLiteralText(text, 1))
            {
                if (text.front() == 'L') return "wchar";
                if (text.front() == 'u') return "c16";
                if (text.front() == 'U') return "c32";
            }
        }
        const bool negative = !text.empty() && text.front() == '-';
        const bool signedLiteral = negative || (!text.empty() && text.front() == '+');
        std::string_view digits = signedLiteral ? text.substr(1) : text;
        if (digits.empty())
            return "";
        if (!std::isdigit((unsigned char)digits.front()) && digits.front() != '.')
            return "";
        const bool hexadecimal = digits.size() > 2 && digits[0] == '0'
            && (digits[1] == 'x' || digits[1] == 'X');
        // In a hex literal 'f' is a digit (0x7f, 0xFFFFFFFFFFFFFFFF) unless it follows a hex-float exponent.
        const bool hasFloatSuffix = (digits.back() == 'f' || digits.back() == 'F')
            && (!hexadecimal || digits.find_first_of("pP") != std::string_view::npos);
        const bool hasLongFloatSuffix = digits.back() == 'l' || digits.back() == 'L';
        std::string_view floatingDigits = digits;
        if (hasFloatSuffix || hasLongFloatSuffix) floatingDigits.remove_suffix(1);
        const bool floatingLiteral = floatingDigits.find('.') != std::string_view::npos
            || (hexadecimal
                ? floatingDigits.find_first_of("pP") != std::string_view::npos
                : floatingDigits.find_first_of("eE") != std::string_view::npos);
        if (floatingLiteral)
        {
            // The whole text must be ONE floating literal: `1e3+1` or `1.0f*2` is an expression,
            // whose C++ type comes from its operands (CxxScalarArithmeticIdentity), not its text.
            std::string_view rest = hexadecimal ? floatingDigits.substr(2) : floatingDigits;
            auto isDigit = [&](char c) {
                return hexadecimal ? std::isxdigit((unsigned char)c) != 0
                                   : std::isdigit((unsigned char)c) != 0;
            };
            size_t pos = 0;
            while (pos < rest.size() && (isDigit(rest[pos]) || rest[pos] == '.')) ++pos;
            if (pos < rest.size() && (hexadecimal ? (rest[pos] == 'p' || rest[pos] == 'P')
                                                  : (rest[pos] == 'e' || rest[pos] == 'E')))
            {
                ++pos;
                if (pos < rest.size() && (rest[pos] == '+' || rest[pos] == '-')) ++pos;
                const size_t exponentStart = pos;
                while (pos < rest.size() && std::isdigit((unsigned char)rest[pos])) ++pos;
                if (pos == exponentStart) return "";
            }
            if (pos != rest.size() || std::count(rest.begin(), rest.end(), '.') > 1)
                return "";
            return hasLongFloatSuffix ? "longdouble" : hasFloatSuffix ? "float" : "double";
        }
        if (hasFloatSuffix)
            return "";
        // Integer suffix (u/U, l/L, ll/LL in the grammar's orders): only a canonical spelling has one.
        bool unsignedSuffix = false;
        int longSuffix = 0;
        {
            char firstL = 0;
            while (!digits.empty())
            {
                const char c = digits.back();
                if (c == 'u' || c == 'U')
                {
                    if (unsignedSuffix) return "";
                    unsignedSuffix = true;
                }
                else if (c == 'l' || c == 'L')
                {
                    if (longSuffix > 0 && c != firstL) return "";
                    if (++longSuffix > 2) return "";
                    firstL = c;
                }
                else
                    break;
                digits.remove_suffix(1);
            }
        }
        const bool suffixed = unsignedSuffix || longSuffix > 0;
        int base = 10;
        if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'))
        {
            base = 16;
            digits.remove_prefix(2);
        }
        else if (digits.size() > 2 && digits[0] == '0' && (digits[1] == 'b' || digits[1] == 'B'))
        {
            base = 2;
            digits.remove_prefix(2);
        }
        else if (digits.size() > 1 && digits[0] == '0')
        {
            base = 8;
            digits.remove_prefix(1);
        }
        if (digits.empty())
            return "";

        uint64_t value = 0;
        auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
        if (parsed.ec != std::errc() || parsed.ptr != digits.data() + digits.size())
            return "";   // an unsupported suffix, an operator, or out of u64 range

        if (!negative || suffixed)
        {
            // The sign of a suffixed literal (`-1L`) is an operator; the magnitude takes the ladder.
            const IntegerLiteralRung rung = IntegerLiteralLadderPick(value, base != 10, unsignedSuffix, longSuffix);
            if (rung == IntegerLiteralRung::None) return "";
            if (suffixed && suffixedInteger != nullptr) *suffixedInteger = true;
            switch (rung)
            {
            case IntegerLiteralRung::Int: return "int";
            case IntegerLiteralRung::UInt: return "u32";
            case IntegerLiteralRung::Long: return "long";
            case IntegerLiteralRung::ULong: return "ulong";
            case IntegerLiteralRung::I64: return "i64";
            case IntegerLiteralRung::U64: return "u64";
            default: return "";
            }
        }
        // Unsuffixed negative: a folded signed literal, as before the ladder (int, then long/i64).
        const uint64_t intMax = (uint64_t)std::numeric_limits<int32_t>::max();
        if (value <= intMax + 1)
            return "int";
        const uint64_t i64Max = (uint64_t)std::numeric_limits<int64_t>::max();
        if (value > i64Max + 1)
            return "";
        return longBits_ == 64 ? "long" : "i64";
}

std::string LLVMBackend::IntegerParameterIdentity(const TypeAndValue& param) const
{
        if (param.Pointer || param.IsArrayView || param.ConstArraySize > 0 || param.IsSimd
            || param.IsFunctionPointer || param.IsInterface || param.IsAlias
            || param.IsRvalueRef || param.IsCxxRefToPointer)
            return "";
        std::string name = param.TypeName;
        if (auto it = enumBackingTypes.find(name); it != enumBackingTypes.end())
            name = it->second;
        TypeAndValue probe;
        probe.TypeName = name;
        if (name == "bool" || probe.IsInteger() == -1)
            return "";
        return name;
}

// C++ member ranking needs declared integer identity, which widths cannot distinguish on Windows.
std::string LLVMBackend::CxxIntegerParameterIdentity(const FunctionSymbol& candidate, size_t index,
                                                      const TypeAndValue& param) const
{
        if (param.Pointer || param.IsArrayView || param.ConstArraySize > 0 || param.IsSimd
            || param.IsFunctionPointer || param.IsInterface || param.IsCxxRefToPointer)
            return "";
        auto identityFromSpelling = [&](const std::string& spelling) -> std::string {
            std::string compact;
            compact.reserve(spelling.size());
            for (char c : spelling)
                if (!std::isspace((unsigned char)c)) compact += c;
            while (compact.ends_with("&&") || compact.ends_with('&'))
                compact.resize(compact.size() - (compact.ends_with("&&") ? 2 : 1));
            if (compact.starts_with("const")) compact.erase(0, 5);
            if (compact.starts_with("volatile")) compact.erase(0, 8);
            if (compact.find('*') != std::string::npos) return {};
            if (const char* identity = CxxCompactIntegerSpellingToCflat(compact)) return identity;
            return {};
        };
        const std::string declaredSpelling = CxxReferenceParameterSpelling(candidate, index);
        if (declaredSpelling.find('*') != std::string::npos) return "";
        if (std::string identity = identityFromSpelling(declaredSpelling); !identity.empty())
            return identity;

        const std::string integerIdentity = IntegerParameterIdentity(param);
        return integerIdentity.empty() ? param.TypeName : integerIdentity;
}

/*
 * A call argument keeps its integer identity in one of three places: TypeName (unsigned values and
 * enums keep it), InferSourceTypeName (the call site drops a signed primitive's TypeName on
 * purpose), or LiteralIdentity (an unsuffixed literal). A recorded name must agree with the
 * lowered width - a literal may lower narrower than the identity it ranks as, never wider.
 */
std::string LLVMBackend::IntegerArgumentIdentity(const NamedVariable& arg, bool cxxCandidate) const
{
        const TypeAndValue& tv = arg.TypeAndValue;
        // Native ulong/u64 and long/i64 are distinct names of one width: a C++ suffix identity would tie them.
        const std::string& literalIdentity = !cxxCandidate && arg.LiteralIdentitySuffixed
            && arg.LiteralIdentity != "long" ? std::string() : arg.LiteralIdentity;
        if (tv.Pointer || tv.IsArrayView || tv.ConstArraySize > 0 || tv.IsSimd
            || tv.IsFunctionPointer || tv.IsInterface)
            return "";
        if (arg.BaseType == nullptr || !arg.BaseType->isIntegerTy() || arg.BaseType->isIntegerTy(1))
            return "";
        const int loweredBits = (int)arg.BaseType->getIntegerBitWidth();

        auto resolved = [&](const std::string& name) -> std::string {
            auto it = enumBackingTypes.find(name);
            return it != enumBackingTypes.end() ? it->second : name;
        };
        auto integerBits = [](const std::string& name) {
            TypeAndValue probe;
            probe.TypeName = name;
            return name == "bool" ? -1 : probe.IsInteger();
        };

        // A suffixed unsigned literal carries a lowered name (`1UL` -> u64) that is not its C++
        // type (`unsigned long`); the exact spelling recorded from the source wins at equal width.
        if (cxxCandidate && !literalIdentity.empty() && (!tv.TypeName.empty() || !arg.InferSourceTypeName.empty())
            && integerBits(literalIdentity) == loweredBits)
            return literalIdentity;
        // An arithmetic result ranks as its C++ type (`ul + 1` is `unsigned long`, typed u64).
        if (cxxCandidate && !arg.CxxArithIdentity.empty() && literalIdentity.empty()
            && ResolveEnumTypeName(tv.TypeName).empty() && integerBits(arg.CxxArithIdentity) == loweredBits)
            return arg.CxxArithIdentity;
        for (const std::string* recorded : { &tv.TypeName, &arg.InferSourceTypeName })
        {
            if (recorded->empty())
                continue;
            std::string name = resolved(*recorded);
            return integerBits(name) == loweredBits ? name : "";
        }
        if (!literalIdentity.empty() && integerBits(literalIdentity) >= loweredBits)
            return literalIdentity;
        return "";
}

// Cost of binding an integer argument to an integer parameter: 0 identity-exact, then
// value-preserving promotion (C++ integral promotion to `int` first, then the narrowest
// destination), then conversion (same width different identity, sign change, narrowing).
static constexpr int kIntegerConversionCost = 1000;   // above every promotion cost (1 + bits)

int LLVMBackend::RankIntegerConversion(const std::string& argIdentity, const std::string& paramIdentity,
                                       bool cxxCandidate)
{
        if (CanonicalPrimitiveTypeName(argIdentity) == CanonicalPrimitiveTypeName(paramIdentity))
            return 0;

        TypeAndValue argType;
        argType.TypeName = argIdentity;
        TypeAndValue paramType;
        paramType.TypeName = paramIdentity;
        const int argBits = argType.IsInteger();
        const int paramBits = paramType.IsInteger();
        const bool argUnsigned = argType.IsUnsignedInteger() != -1;
        const bool paramUnsigned = paramType.IsUnsignedInteger() != -1;

        // Same signedness, or unsigned into a STRICTLY wider signed type.
        const bool promotion = argBits < paramBits && (argUnsigned == paramUnsigned || argUnsigned);
        if (!promotion)
            return kIntegerConversionCost;
        if (CanonicalPrimitiveTypeName(paramIdentity) == "int")
            return 1;
        // C++ [conv.prom] promotes only to int: any other widening into a C++ parameter is a
        // conversion (LLP64 'long' -> 'long long' ties with 'long' -> 'unsigned long', as in clang).
        if (cxxCandidate)
            return kIntegerConversionCost;
        return 1 + paramBits;
}

// Per-element scalar call viability and cost of a tuple literal against a tuple parameter.
// nullopt: not a tuple-literal-to-tuple case. -1: refused. Otherwise the summed conversion cost.
std::optional<int> LLVMBackend::TupleLiteralElementCost(const NamedVariable& argument,
                                                        const TypeAndValue& parameter, bool cxx)
{
    if (argument.TypeAndValue.Pointer || parameter.Pointer || parameter.IsAlias
        || parameter.IsRvalueRef || !argument.IsTupleLiteral)
        return std::nullopt;
    const std::string sourceName = ResolveTypeAlias(argument.TypeAndValue.TypeName);
    const std::string targetName = ResolveTypeAlias(parameter.TypeName);
    if (MangledBase(sourceName) != "tuple" || MangledBase(targetName) != "tuple")
        return std::nullopt;
    const auto source = dataStructures.find(sourceName);
    const auto target = dataStructures.find(targetName);
    if (source == dataStructures.end() || target == dataStructures.end()
        || source->second.StructFields.size() != target->second.StructFields.size())
        return -1;
    int cost = 0;
    for (size_t i = 0; i < source->second.StructFields.size(); ++i)
    {
        const auto& from = source->second.StructFields[i];
        const auto& to = target->second.StructFields[i];
        if (i < argument.TupleLiteralElements.size()
            && argument.TupleLiteralElements[i].IsNullptrLiteral && to.Pointer)
        {
            cost += 2;
            continue;
        }
        if (ResolveTypeAlias(from.TypeName) == ResolveTypeAlias(to.TypeName)
            && from.Pointer == to.Pointer && from.ElemPointer == to.ElemPointer)
            continue;
        if (from.Pointer || to.Pointer || from.ElemPointer || to.ElemPointer)
            return -1;
        NamedVariable element;
        if (i < argument.TupleLiteralElements.size())
            element = argument.TupleLiteralElements[i];
        else
        {
            element.TypeAndValue = from;
            element.BaseType = GetType(from);
        }
        const ScalarArgConversion conversion = ClassifyScalarArgConversion(element, to);
        // A native call refuses an integer element into a floating parameter (scalar rule).
        if (conversion == ScalarArgConversion::Widen && !cxx
            && CallArgumentIntegerBits(element) != -1 && FloatingBitsOfName(to.TypeName) != -1)
            return -1;
        if (conversion != ScalarArgConversion::Exact
            && conversion != ScalarArgConversion::Widen
            && conversion != ScalarArgConversion::PromotedNarrow)
            return -1;
        if (conversion == ScalarArgConversion::Widen)
        {
            if (from.IsInteger() != -1 && to.IsInteger() != -1)
                cost += RankIntegerConversion(from.TypeName, to.TypeName, cxx);
            else
                cost += kIntegerConversionCost;
        }
    }
    return cost;
}

/*
 * Ranks only what C++ ranks without further context: arithmetic to arithmetic (by value or
 * through a `const T&`), a class value to its own class, and a class value through a conversion
 * operator to an arithmetic parameter. Enums, pointers, views, other references and every
 * other class binding stay -1, so a candidate carrying one is never compared. Rank -2 marks the
 * implicit object parameter of a member, equal only to another member's.
 */
// Recover the original decorated declaration name from a generated default-argument wrapper.
std::string LLVMBackend::CxxDeclarationLinkageName(std::string name)
{
        constexpr std::string_view prefix = "__cflat_dflt_";
        if (!name.starts_with(prefix)) return name;
        name.erase(0, prefix.size());
        const size_t suffix = name.rfind('_');
        if (suffix == std::string::npos || suffix + 1 == name.size()
            || !std::all_of(name.begin() + suffix + 1, name.end(), [](char c) {
                   return c >= '0' && c <= '9'; }))
            return name;
        name.resize(suffix);
        std::string linkage;
        linkage.reserve(name.size());
        auto hexValue = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < name.size(); ++i)
        {
            if (name[i] == '_' && i + 2 < name.size())
            {
                const int high = hexValue(name[i + 1]);
                const int low = hexValue(name[i + 2]);
                if (high >= 0 && low >= 0)
                {
                    linkage += (char)((high << 4) | low);
                    i += 2;
                    continue;
                }
            }
            linkage += name[i];
        }
        return linkage;
}

/*
 * A class `source` converting to a class `target` both through an implicit `operator target()`
 * and an implicit `target(source&)` constructor whose object bindings are equally qualified:
 * C++ copy-initialization finds the two equally good (clang: "conversion ... is ambiguous").
 * Returns the two spellings, or nothing when either is missing or one binding is better.
 */
std::vector<std::string> LLVMBackend::CxxClassConversionTies(const std::string& source,
                                                             const std::string& target,
                                                             bool sourceConst) const
{
        CxxClassConversionPair pair;
        if (!FindCxxClassConversionPair(source, target, pair, sourceConst) || pair.operatorConst != pair.ctorConst)
            return {};
        return { "operator " + pair.targetSpelling + "()" + (pair.operatorConst ? " const" : ""),
                 pair.targetSpelling + "(" + pair.ctorParam + ")" };
}

// A non-const `operator target()` against a `target(const source&)` constructor: the operator's
// implied object binds `source&`, less cv-qualified, so C++ calls the operator (3.2.6).
bool LLVMBackend::CxxConversionOperatorBindsBetter(const std::string& source,
                                                   const std::string& target, bool sourceConst) const
{
        CxxClassConversionPair pair;
        return FindCxxClassConversionPair(source, target, pair, sourceConst) && !pair.operatorConst && pair.ctorConst;
}

/*
 * The implicit `operator target()` of class `source` (no ref-qualifier) and the implicit
 * `target(source&)` / `target(const source&)` constructor, with each binding's constness.
 */
bool LLVMBackend::FindCxxClassConversionPair(const std::string& source, const std::string& target,
                                             CxxClassConversionPair& out, bool sourceConst) const
{
        std::string sourceSpelling;
        std::string targetSpelling;
        auto sourceIt = cxxRecordEntries_.find(source);
        auto targetIt = cxxRecordEntries_.find(target);
        if (sourceIt == cxxRecordEntries_.end() || targetIt == cxxRecordEntries_.end()
            || !CxxSpellingForCflatType(source, sourceSpelling)
            || !CxxSpellingForCflatType(target, targetSpelling))
            return false;
        sourceSpelling = SqueezeCxxSpelling(sourceSpelling);
        targetSpelling = SqueezeCxxSpelling(targetSpelling);
        int operatorConst = -1;
        for (const auto& m : sourceIt->second.members)
            if (m.isConversion && !m.isExplicit && !m.isDeleted
                && m.refQualifier == cflat_cinterop::CxxRefQualifierNone
                && SqueezeCxxSpelling(m.retType) == targetSpelling && (m.isConst || !sourceConst))
                // CVTIE: a non-const operator beats its const twin on a non-const object, whatever the order.
                operatorConst = operatorConst == 0 || !m.isConst ? 0 : 1;
        if (operatorConst < 0)
            return false;
        // The equally qualified constructor first: it is the one that ties with the operator.
        for (int ctorConst : { operatorConst, 1 - operatorConst })
            for (const auto& m : targetIt->second.members)
            {
                // CVTIE r2: `T(S&)` cannot take a const source.
                if (sourceConst && ctorConst == 0) continue;
                if (m.kind != cflat_cinterop::RawCxxMember::Constructor || m.isExplicit
                    || m.isDeleted || m.paramTypes.size() != 2
                    || SqueezeCxxSpelling(m.paramTypes[1])
                           != SqueezeCxxSpelling((ctorConst ? "const " : "") + sourceSpelling + " &"))
                    continue;
                out.operatorConst = operatorConst;
                out.ctorConst = ctorConst;
                out.targetSpelling = targetSpelling;
                out.ctorParam = m.paramTypes[1];
                return true;
            }
        return false;
}

bool LLVMBackend::CxxDeductionWrapperDeducesOtherForCall(const FunctionSymbol& candidate,
                                                         const std::vector<NamedVariable>& args) const
{
        if (!candidate.IsCxx || cxxDeductionWrappers_.count(candidate.UniqueName) == 0) return false;
        for (size_t i = 0; i < args.size() && i < candidate.Parameters.size(); ++i)
        {
            if (candidate.IsMethod && i == 0) continue;
            if (CxxDeductionWrapperDeducesOther(args[i], candidate.Parameters[i],
                    CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i)), candidate, i))
                return true;
        }
        return false;
}

bool LLVMBackend::CxxDeductionWrapperDeducesOther(const NamedVariable& arg, const TypeAndValue& param,
                                                  bool paramSpelledNullptrT,
                                                  const FunctionSymbol& candidate,
                                                  size_t paramIndex) const
{
        const bool paramNull = param.IsCxxNullptrT || paramSpelledNullptrT;
        const bool argNull = IsCxxNullTypedArgument(arg);
        if (argNull || paramNull) return argNull != paramNull;
        const TypeAndValue& a = arg.TypeAndValue;
        // A C++ enum keeps its own name; CxxSpellingForCflatType would answer its backing type.
        auto spellIdentity = [&](const std::string& type, std::string& out) {
            const std::string enumKey = ResolveEnumTypeName(type);
            if (enumKey.empty()
                || !(IsCxxForeignNamespace(enumKey) || IsCxxForeignTypeRegistered(enumKey)
                     || (cxxTypeOwnerGroup_.count(enumKey) != 0
                         && cxxUnnamedEnumAliases_.count(enumKey) == 0
                         && cxxUnnamedEnumAliases_.count(type) == 0)))
                return CxxSpellingForCflatType(type, out);
            out = enumKey;
            for (size_t pos = 0; (pos = out.find('.', pos)) != std::string::npos; pos += 2)
                out.replace(pos, 1, "::");
            return true;
        };
        std::string parameterSpelling = CxxReferenceParameterSpelling(candidate, paramIndex);
        if (parameterSpelling.empty() && !param.TypeName.empty())
            spellIdentity(param.TypeName, parameterSpelling);
        auto scalar = [](llvm::Type* t) {
            return t != nullptr && (t->isIntegerTy() || t->isFloatingPointTy());
        };
        if (!a.Pointer && !param.Pointer && !parameterSpelling.empty()
            && scalar(arg.BaseType) && scalar(GetType(param)))
        {
            // An enum TypeName is the identity; then an arithmetic result's (`ulong` for a
            // `ul + 1` typed u64), then the declared source, as the request spelled them.
            const bool enumTypeName = !a.TypeName.empty()
                && (a.IsScopedEnum || !ResolveEnumTypeName(a.TypeName).empty());
            // Only an identity that still lowers to the value (`!(l + 1)` is bool, not long).
            const std::string arith = CxxArithIdentityForArgument(arg,
                arg.Primary != nullptr ? arg.Primary->getType() : arg.BaseType);
            std::string sourceType = enumTypeName ? a.TypeName
                : !arith.empty() ? arith
                : arg.InferSourceTypeName.empty() ? a.TypeName : arg.InferSourceTypeName;
            std::string argumentSpelling;
            if (!sourceType.empty() && spellIdentity(sourceType, argumentSpelling))
            {
                // Compare the bare type: no cv, reference or elaborated `enum` keyword.
                auto canonical = [](const std::string& spelling) {
                    std::string out;
                    std::string word;
                    auto flush = [&] {
                        if (word != "const" && word != "volatile" && word != "enum")
                            out += word;
                        word.clear();
                    };
                    for (char c : spelling)
                    {
                        if (std::isalnum((unsigned char)c) || c == '_') word += c;
                        else
                        {
                            flush();
                            if (!std::isspace((unsigned char)c) && c != '&') out += c;
                        }
                    }
                    flush();
                    return out;
                };
                if (canonical(argumentSpelling) != canonical(parameterSpelling)) return true;
            }
        }
        auto plainPointer = [](const TypeAndValue& t) {
            return t.Pointer && !t.IsFunctionPointer && !t.IsArrayView && !t.IsInterface
                && t.ConstArraySize == 0;
        };
        if (!plainPointer(a) || !plainPointer(param)) return false;
        // A primitive pointer argument keeps its pointee only in InferSourceTypeName (the
        // request spells it from there); unknown -> no verdict. A void* parameter has no name.
        // A decayed fixed array (`char[4]` binds a `char**`-shaped parameter) or any other
        // depth disagreement is not a pointee question: no verdict, scoring judges it.
        if (llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType) || a.ElemPointer != param.ElemPointer)
            return false;
        const std::string argPointee = !a.TypeName.empty() ? a.TypeName : arg.InferSourceTypeName;
        if (argPointee.empty()) return false;
        auto spell = [&](const std::string& pointee, bool elemPointer, std::string& out) {
            std::string cflat = pointee + "*";
            if (elemPointer) cflat += "*";
            return CxxSpellingForCflatType(cflat, out);
        };
        std::string argSpelling, paramSpelling;
        return spell(argPointee, a.ElemPointer, argSpelling)
            && spell(param.TypeName.empty() ? std::string("void") : param.TypeName,
                     param.ElemPointer, paramSpelling)
            && argSpelling != paramSpelling;
}

bool LLVMBackend::CxxConstScalarBindsTemporary(const FunctionSymbol& candidate, size_t paramIndex,
                                               const TypeAndValue& param, const NamedVariable& arg) const
{
        // Const-ness comes from the spelled signature, as RankCxxConversionSequences reads it.
        if (!candidate.IsCxx || arg.TypeAndValue.Pointer || !param.IsAlias || param.IsRvalueRef
            || param.ElemPointer || param.IsCxxRefToPointer || param.IsFunctionPointer)
            return false;
        const int referenceCv = CxxSpellingCv(CxxReferenceParameterSpelling(candidate, paramIndex))
            | (param.CxxConstRef() || param.PointeeConstBit() ? 1 : 0);
        if ((referenceCv & 1) == 0) return false;
        const TypeAndValue referent = ScalarArgumentReferent(param);
        TypeAndValue probe;
        probe.TypeName = referent.TypeName;
        if (referent.TypeName == "bool" || (probe.IsInteger() == -1 && probe.IsFloatingPoint() == -1)
            || enumBackingTypes.count(arg.TypeAndValue.TypeName) != 0)
            return false;
        return arg.TypeAndValue.TypeName != referent.TypeName;
}

// Volatile and restrict levels are not modelled: a pointer naming one keeps the legacy overload path.
static bool CxxDeepPointerNamesCvrQualifier(const LLVMBackend::TypeAndValue& got,
                                            const LLVMBackend::TypeAndValue& param, const std::string& spelling)
{
    return got.IsCxxPointeeVolatile || got.CxxSpelledCvrQualifier || param.IsCxxPointeeVolatile
        || param.CxxSpelledCvrQualifier || CxxSpellingHasCvrQualifier(spelling);
}

// Master collapsed an imported depth >= 3 pair to one void**: when both sides name cvr it stays exact.
static bool CxxDeepPointerBothNameCvr(const LLVMBackend::TypeAndValue& got,
                                      const LLVMBackend::TypeAndValue& param, const std::string& spelling)
{
    return param.ValuePointerDepth() >= 3 && got.CxxSpelledCvrQualifier
        && (param.IsCxxPointeeVolatile || param.CxxSpelledCvrQualifier || CxxSpellingHasCvrQualifier(spelling));
}

// The target names volatile or restrict at depth >= 2 and the source names none: IsCxxDeepQualificationConversion
// judges the added qualifiers per level.
bool LLVMBackend::CxxDeepTargetAddsCvrOnly(const TypeAndValue& got, const TypeAndValue& param,
                                           const std::string& spelling)
{
    return param.ValuePointerDepth() >= 2 && got.Pointer && got.ValuePointerDepth() == param.ValuePointerDepth()
        && !got.IsCxxPointeeVolatile && !got.CxxSpelledCvrQualifier
        && CxxDeepPointerNamesCvrQualifier(got, param, spelling);
}

bool LLVMBackend::CxxDeepCvrAddRefused(const TypeAndValue& got, uint32_t sourceMask,
                                       const TypeAndValue& param, const std::string& spelling)
{
    return CxxDeepTargetAddsCvrOnly(got, param, spelling)
        && !IsCxxDeepQualificationConversion(got, sourceMask, param, spelling);
}

// A by-value pointer conversion valid under [conv.qual]. False when it drops a const or changes shape.
bool LLVMBackend::IsCxxDeepQualificationConversion(const TypeAndValue& got, uint32_t sourceMask,
                                                   const TypeAndValue& param, const std::string& spelling)
{
    const int depth = param.ValuePointerDepth();
    if (depth < 2 || got.ValuePointerDepth() != depth || param.IsAlias || param.IsCxxRefToPointer
        || param.IsRvalueRef || spelling.find_first_of("()[]&") != std::string::npos)
        return false;
    const uint32_t targetMask = spelling.empty() ? param.PointeeConstMask()
                                                 : CxxSpellingPointeeConstMask(spelling, depth);
    if ((sourceMask & targetMask) != sourceMask) return false;
    // Volatile / restrict the target adds at a level are judged like added const: the same [conv.qual]
    // rule, every level above must be const in the target. A source naming cvr keeps the exact-pair test.
    uint32_t targetCvr = 0;
    if (CxxDeepPointerNamesCvrQualifier(got, param, spelling))
    {
        if (got.IsCxxPointeeVolatile || got.CxxSpelledCvrQualifier)
            return CxxDeepPointerBothNameCvr(got, param, spelling);
        if (spelling.empty() || !CxxSpellingPointeeCvrMask(spelling, depth, targetCvr)) return false;
    }
    const uint32_t targetAll = targetMask | targetCvr;
    for (int level = 0; level < depth - 1; ++level)
    {
        const uint32_t higher = LLVMBackend::TypeAndValue::ConstBitsBelow(depth)
            & ~LLVMBackend::TypeAndValue::ConstBitsThrough(level);
        if (((targetAll ^ sourceMask) & LLVMBackend::TypeAndValue::ConstBitAt(level)) != 0
            && (targetMask & higher) != higher)
            return false;
    }
    return true;
}

bool LLVMBackend::CxxDeepClassPointerArgInvalid(const FunctionSymbol& candidate, size_t index,
                                                const NamedVariable& arg, const TypeAndValue& param) const
{
    const TypeAndValue& got = arg.TypeAndValue;
    if (!candidate.IsCxx || (candidate.IsMethod && index == 0) || !param.Pointer || param.IsAlias
        || param.IsCxxRefToPointer || param.IsRvalueRef || param.IsFunctionPointer
        || param.IsArrayView || !got.Pointer || got.IsFunctionPointer || got.IsArrayView)
        return false;
    const int depth = param.ValuePointerDepth();
    if (depth < 2 || got.ValuePointerDepth() != depth) return false;
    const std::string from = ResolveTypeAlias(got.TypeName);
    const std::string to = ResolveTypeAlias(param.TypeName);
    if (from.empty() || to.empty() || !IsCxxRecord(from) || !IsCxxRecord(to)) return false;
    if (from != to) return true;
    const uint32_t sourceMask = got.PointeeConstMask() | (CxxArgumentPointeeConst(arg) ? 1u : 0u);
    const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
    const uint32_t targetMask = spelling.empty() || spelling.find_first_of("()[]&") != std::string::npos
        ? param.PointeeConstMask() : CxxSpellingPointeeConstMask(spelling, depth);
    // Only ADDED const is judged here: a CFlat `const T**` fills every level, and a dropped
    // level is the pointee-const relation's refusal.
    if ((targetMask & ~sourceMask) == 0) return false;
    return !IsCxxDeepQualificationConversion(got, sourceMask & targetMask, param, spelling);
}

// A pointer value of depth >= 2 (not `&x`) at a `void*`-shaped parameter or a same-depth pointer to
// another type: never an exact match, so PreferCxxDeepPointerExact may rank it below one.
bool LLVMBackend::IsCxxDeepPointerNonExactParam(const FunctionSymbol& candidate, size_t index,
                                                const NamedVariable& arg, const TypeAndValue& param) const
{
        const TypeAndValue& got = arg.TypeAndValue;
        if (!candidate.IsCxx || (candidate.IsMethod && index == 0) || !got.Pointer
            || got.ValuePointerDepth() < 2 || got.IsArrayView || got.ConstArraySize != 0
            || got.IsFunctionPointer || got.IsInterface || arg.IsCxxAddressOfPointerValue
            || !param.Pointer || param.IsRvalueRef || param.IsCxxNullptrT || param.IsFunctionPointer
            || param.IsArrayView || IsNullPointerConstantArgument(arg, true))
            return false;
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (param.TypeName == "void" && param.ValuePointerDepth() == 1)
            return !CxxSpellingIsNullptrT(spelling)
                && (param.IsCxxRefToPointer ? IsCxxConstRefToPointerSpelling(spelling) : !param.IsAlias);
        const std::string& gotName = got.TypeName.empty() ? arg.InferSourceTypeName : got.TypeName;
        return !param.IsAlias && !param.IsCxxRefToPointer && !gotName.empty() && !param.TypeName.empty()
            && param.ValuePointerDepth() == got.ValuePointerDepth()
            && ResolveTypeAlias(gotName) != ResolveTypeAlias(param.TypeName);
}

void LLVMBackend::PreferCxxDeepPointerExact(const std::vector<std::vector<CxxConversionRank>*>& candidates)
{
        for (const auto* exact : candidates)
            for (size_t i = 0; i < exact->size(); ++i)
                if ((*exact)[i].deepPointerExact)
                    for (auto* other : candidates)
                        if (other->size() == exact->size() && (*other)[i].deepPointerOther
                            && (*other)[i].rank == -1)
                        {
                            (*other)[i].rank = 2;
                            (*other)[i].cxxViable = true;
                        }
}

std::vector<LLVMBackend::CxxConversionRank> LLVMBackend::RankCxxConversionSequences(
        const std::vector<NamedVariable>& arguments, const FunctionSymbol& candidate,
        bool allowTemplateClassConversion)
{
        auto integerBits = [](const std::string& name) {
            TypeAndValue probe;
            probe.TypeName = name;
            return probe.IsInteger();
        };
        auto spellingCv = [](std::string_view spelling) { return CxxSpellingCv(spelling); };
        auto referenceCvIsKnown = [&](const FunctionSymbol& candidate, size_t index,
                                      const std::string& spelling) {
            return CxxReferenceCvIsKnown(candidate, index, spelling);
        };
        auto primitiveWidth = [&](const std::string& name) {
            if (name == "float") return 32;
            if (name == "double") return 64;
            return integerBits(name);
        };
        // Character types promote to their underlying type, not to `int`; leave them unjudged.
        auto arithmeticName = [&](const std::string& name) -> std::string {
            if (name == "bool" || name == "float" || name == "double" || name == "longdouble") return name;
            if (name == "wchar" || name == "c16" || name == "c32" || name == "c8") return "";
            return integerBits(name) > 0 ? CanonicalPrimitiveTypeName(name) : "";
        };
        auto argumentIdentity = [&](const NamedVariable& arg) -> std::string {
            const TypeAndValue& tv = arg.TypeAndValue;
            if (tv.Pointer || tv.ElemPointer || tv.IsArrayView || tv.ConstArraySize > 0 || tv.IsSimd
                || tv.IsFunctionPointer || tv.IsInterface || tv.IsScopedEnum
                || enumBackingTypes.count(tv.TypeName) != 0 || IsScopedEnumTypeName(tv.TypeName)
                || arg.BaseType == nullptr)
                return "";
            if (arg.BaseType->isIntegerTy(1))
                return "bool";
            if (arg.BaseType->isIntegerTy())
                return arithmeticName(IntegerArgumentIdentity(arg));
            if (!arg.BaseType->isFloatTy() && !arg.BaseType->isDoubleTy())
                return "";
            // An unsuffixed floating literal is a C++ `double` even where it lowers as a float.
            // A built-in arithmetic result ranks as its C++ type (`1e3 + 1` is double, typed float).
            const std::string arith = CxxArithIdentityForArgument(arg, arg.BaseType);
            for (const std::string* recorded : { &arg.LiteralIdentity, &arith, &tv.TypeName, &arg.InferSourceTypeName })
                if (*recorded == "float" || *recorded == "double"
                    || (*recorded == "longdouble" && arg.BaseType->isDoubleTy()))
                    return *recorded;
            if (!tv.TypeName.empty() || !arg.InferSourceTypeName.empty())
                return "";
            return arg.BaseType->isFloatTy() ? "float" : "double";
        };
        auto enumArgumentType = [&](const NamedVariable& arg) {
            std::string name = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
            if (name.empty()) name = ResolveEnumTypeName(arg.InferSourceTypeName);
            if (name.empty() && arg.HasOriginalArgumentType)
                name = ResolveEnumTypeName(arg.OriginalArgumentType.TypeName);
            return name;
        };
        auto arithmeticRank = [&](const std::string& from, const std::string& to) {
            if (from == to) return 0;
            if (from == "float" && to == "double") return 1;
            // Integral promotion: bool and every integer type narrower than int, to int.
            if (to == "int" && (from == "bool" || (integerBits(from) > 0 && integerBits(from) < 32)))
                return 1;
            return 2;
        };
        auto classConversionOperator = [&](const NamedVariable& source,
                                           const TypeAndValue& target,
                                           int& second) -> std::string {
            const std::string& sourceType = source.TypeAndValue.TypeName;
            const auto record = cxxRecordEntries_.find(sourceType);
            if (record == cxxRecordEntries_.end() || !IsCxxRecord(target.TypeName)) return {};
            const int sourceCv = CxxReceiverCv(source);
            const bool sourceLvalue = source.CxxLvalueKind == 1
                || (source.CxxLvalueKind == 2 && !source.IsRvalue);
            const bool sourceRvalue = IsCxxRvalueReferenceArgument(source);
            std::string bestFunction;
            int bestReceiverRank = std::numeric_limits<int>::max();
            int bestSecond = std::numeric_limits<int>::max();
            bool tied = false;
            // Conversion functions are inherited from public non-virtual bases; a derived
            // conversion to the same type hides the base one along that inheritance path only.
            auto visit = [&](auto& self, const std::string& recordName,
                             std::set<std::string> declaredTargets) -> void {
            const auto found = cxxRecordEntries_.find(recordName);
            if (found == cxxRecordEntries_.end()) return;
            std::vector<std::string> ownTargets;
            for (const auto& member : found->second.members)
            {
                if (!member.isConversion) continue;
                if (declaredTargets.count(member.retType)) continue;
                ownTargets.push_back(member.retType);
                if (member.isExplicit || member.isDeleted
                    || (member.refQualifier == cflat_cinterop::CxxRefQualifierLValue && !sourceLvalue)
                    || (member.refQualifier == cflat_cinterop::CxxRefQualifierRValue && !sourceRvalue)
                    || ((sourceCv & 1) != 0 && !member.isConst))
                    continue;
                TypeAndValue result;
                if (!MapCTypeToTypeAndValue(member.retType, result, true)
                    || !IsCxxRecord(result.TypeName)
                    || (result.Pointer && !result.IsAlias))
                    continue;
                result.DropCxxRef();
                result.Pointer = false;
                result.PointerDepth = 0;
                result.ElemPointer = false;
                result.IsArrayView = false;
                if (result.TypeName != target.TypeName
                    && !IsCxxDerivedToBaseValue(result, target, nullptr))
                    continue;
                const int receiverRank = (sourceCv == 0 && member.isConst) ? 1 : 0;
                const int secondRank = result.TypeName == target.TypeName ? 0 : 2;
                const std::string function = member.linkageName.empty()
                    ? recordName + "." + member.name : member.linkageName;
                if (std::tie(receiverRank, secondRank) < std::tie(bestReceiverRank, bestSecond))
                {
                    bestFunction = function;
                    bestReceiverRank = receiverRank;
                    bestSecond = secondRank;
                    tied = false;
                }
                else if (receiverRank == bestReceiverRank && secondRank == bestSecond
                         && function != bestFunction)
                    tied = true;
            }
            declaredTargets.insert(ownTargets.begin(), ownTargets.end());
            for (const auto& base : found->second.bases)
                if (base.access == cflat_cinterop::AccessPublic && !base.isVirtual)
                    self(self, base.name, declaredTargets);
            };
            visit(visit, sourceType, {});
            if (bestFunction.empty() || tied) return {};
            second = bestSecond;
            return bestFunction;
        };

        std::vector<CxxConversionRank> ranks(arguments.size());
        for (size_t i = 0; i < arguments.size() && i < candidate.Parameters.size(); ++i)
        {
            NamedVariable normalizedUnaryObject;
            const NamedVariable* argument = &arguments[i];
            const TypeAndValue& declaredParam = candidate.Parameters[i];
            if (candidate.IsCxx && !candidate.IsMethod && arguments.size() == 1 && i == 0
                && candidate.SourceName.find("operator") != std::string::npos
                && (declaredParam.IsAlias || declaredParam.IsRvalueRef)
                && declaredParam.TypeName == arguments[i].TypeAndValue.TypeName
                && arguments[i].IsCxxUnaryOperatorReceiver
                && arguments[i].TypeAndValue.Pointer && arguments[i].CxxLvalueKind >= 0)
            {
                // Unary member dispatch carries the operand's address for `this`; the same
                // value is an object reference when ranked against a free operator candidate.
                normalizedUnaryObject = arguments[i];
                TypeAndValue& object = normalizedUnaryObject.TypeAndValue;
                const bool constObject = object.PointeeConstBit() || object.CxxConstRef();
                object.DropCxxRef();
                object.ConstMask = 0;
                object.Pointer = false;
                object.SetCxxConstRef(constObject);
                argument = &normalizedUnaryObject;
            }
            NamedVariable normalizedCharPointerJoin;
            if (candidate.IsCxx)
            {
                normalizedCharPointerJoin = *argument;
                if (NormalizeCxxCharPointerJoin(*this, normalizedCharPointerJoin))
                    argument = &normalizedCharPointerJoin;
            }
            const NamedVariable& arg = *argument;
            // A class pointer parameter bound as `void*` ranks as the class its spelling names.
            TypeAndValue spelledClassParam;
            {
                std::string spelledBase;
                bool bySpelling = false;
                const auto relation = CxxVoidParamClassRelation(
                    candidate, i, candidate.Parameters[i], arg.TypeAndValue, spelledBase, bySpelling);
                if (relation == CxxSpelledParamRelation::Same
                    || (relation == CxxSpelledParamRelation::Base && !bySpelling))
                {
                    spelledClassParam = candidate.Parameters[i];
                    spelledClassParam.TypeName = relation == CxxSpelledParamRelation::Same
                        ? arg.TypeAndValue.TypeName : spelledBase;
                    spelledClassParam.SetPointeeConstBit(
                        CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) == 0);
                }
            }
            const TypeAndValue& param = spelledClassParam.TypeName.empty()
                ? candidate.Parameters[i] : spelledClassParam;
            CxxConversionRank& out = ranks[i];
            out.deepPointerOther = IsCxxDeepPointerNonExactParam(candidate, i, arg, param);
            // The carrier keeps a depth-3 argument's outermost const at its own level, where master's
            // shape check for void* no longer sees it; the conversion would drop that const.
            if (out.deepPointerOther && param.TypeName == "void" && !param.PointeeConstBit()
                && arg.TypeAndValue.ValuePointerDepth() >= 3
                && CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) != 0
                && (arg.TypeAndValue.PointeeConstMask()
                    & TypeAndValue::ConstBitAt(arg.TypeAndValue.ValuePointerDepth() - 1)) != 0)
            {
                out.rank = kCxxNonViableRank;
                continue;
            }
            /*
             * A one-dimensional CFlat array of a primitive element: at `const E (&)[N]` / `E (&)[N]` it
             * binds itself (identity, so it beats any decay to a pointer); at `const E *const &` it
             * decays to a pointer prvalue bound through a temporary, ranked like the by-value
             * `const E *` (array-to-pointer, then qualification), so the two tie as in clang.
             */
            const bool carrierHasArrayExtent = arg.TypeAndValue.ConstArraySize != 0
                || !arg.TypeAndValue.ConstInnerDimensions.empty()
                || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType);
            const TypeAndValue& arraySourceType = arg.HasOriginalArgumentType && !carrierHasArrayExtent
                ? arg.OriginalArgumentType : arg.TypeAndValue;
            const bool fixedArraySource = !arraySourceType.Pointer && !arraySourceType.IsArrayView
                && (arraySourceType.ConstArraySize != 0
                    || !arraySourceType.ConstInnerDimensions.empty()
                    || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType));
            const std::string arraySourceEnumName = fixedArraySource
                ? ResolveEnumTypeName(arraySourceType.TypeName.empty()
                    ? arg.InferSourceTypeName : arraySourceType.TypeName)
                : std::string();
            const bool fixedEnumArraySource = fixedArraySource && !arraySourceEnumName.empty()
                && arraySourceType.ConstInnerDimensions.empty();
            // A view has no fixed extent: like clang's pointer argument, it binds no `E (&)[N]`.
            if (candidate.IsCxx && !(candidate.IsMethod && i == 0)
                && (arg.TypeAndValue.IsArrayView || arraySourceType.IsArrayView)
                && CxxArrayReferenceSpelling(candidate, i))
            {
                out.rank = kCxxNonViableRank;
                out.arrayReferenceBinding = true;
                continue;
            }
            if (candidate.IsCxx && !(candidate.IsMethod && i == 0) && fixedArraySource)
            {
                const std::string sourceElement = CanonicalPrimitiveTypeName(
                    !arraySourceType.TypeName.empty() ? arraySourceType.TypeName : arg.InferSourceTypeName);
                std::vector<uint64_t> sourceDimensions;
                if (arraySourceType.ConstArraySize != 0)
                {
                    sourceDimensions.push_back(arraySourceType.ConstArraySize);
                    sourceDimensions.insert(sourceDimensions.end(),
                        arraySourceType.ConstInnerDimensions.begin(),
                        arraySourceType.ConstInnerDimensions.end());
                }
                else if (!arg.HasOriginalArgumentType)
                    for (llvm::Type* arrayType = arg.BaseType;
                         llvm::isa_and_nonnull<llvm::ArrayType>(arrayType); )
                    {
                        auto* fixedArray = llvm::cast<llvm::ArrayType>(arrayType);
                        sourceDimensions.push_back(fixedArray->getNumElements());
                        arrayType = fixedArray->getElementType();
                    }
                const std::string spelled = CxxReferenceParameterSpelling(candidate, i);
                const size_t declarator = spelled.find("(&");
                if (CxxArrayReferenceSpelling(candidate, i) && declarator != std::string::npos
                    && !sourceDimensions.empty()
                    && (IsPrimitiveTypeName(sourceElement) || !arraySourceEnumName.empty()))
                {
                    TypeAndValue mappedElement;
                    const std::string element = spelled.substr(0, declarator);
                    const auto dimensions = FixedCxxArrayReferenceDimensions(spelled);
                    if (dimensions && MapCTypeToTypeAndValue(element, mappedElement, true)
                        && !mappedElement.Pointer)
                    {
                        const std::string mappedEnumName = ResolveEnumTypeName(mappedElement.TypeName);
                        const bool samePrimitive = IsPrimitiveTypeName(sourceElement)
                            && IsPrimitiveTypeName(mappedElement.TypeName)
                            && CanonicalPrimitiveTypeName(mappedElement.TypeName) == sourceElement;
                        const bool sameEnum = !arraySourceEnumName.empty()
                            && arraySourceEnumName == mappedEnumName;
                        const int sourceElementCv = (arraySourceType.PointeeConstBit() ? 1 : 0)
                            | (arraySourceType.IsCxxPointeeVolatile ? 2 : 0);
                        const int targetElementCv = spellingCv(element);
                        const bool binds = (samePrimitive || sameEnum)
                            && (sourceElementCv & targetElementCv) == sourceElementCv
                            && *dimensions == sourceDimensions && spelled.find("(&&)[") == std::string::npos;
                        out.rank = binds ? 0 : kCxxNonViableRank;
                        out.cxxViable = binds;
                        out.cvBase = sourceElement;
                        out.cv = 0;
                        out.arrayReferenceCv = targetElementCv;
                        out.arrayReferenceBinding = true;
                        out.from = sourceElement;
                        continue;
                    }
                }
                if (param.IsCxxRefToPointer && param.CxxConstRef() && !param.IsRvalueRef
                    && param.ValuePointerDepth() == 1 && !param.IsFunctionPointer
                    && IsPrimitiveTypeName(sourceElement)
                    && CanonicalPrimitiveTypeName(param.TypeName) == sourceElement)
                {
                    const bool targetPointeeConst = param.PointeeConstBit()
                        || spelled.rfind("const ", 0) == 0;
                    out.rank = 0;
                    out.cvBase = sourceElement;
                    out.cv = (targetPointeeConst ? 1 : 0) | kCvPointerRef | kCvReferentConst;
                    out.cxxViable = true;
                    out.from = sourceElement;
                    continue;
                }
            }
            // A C++ `E (&)[N]` / `E (&&)[N]` parameter maps to a plain pointer, but binds only an array:
            // a null constant or a named pointer variable never reaches it. A narrow string literal is
            // an lvalue `const char[len + 1]`: identity at `const char (&)[len + 1]`, nothing else.
            if (candidate.IsCxx && !(candidate.IsMethod && i == 0) && CxxArrayReferenceSpelling(candidate, i)
                && !IsCxxFixedArrayArgument(arg) && !arg.TypeAndValue.IsArrayView)
            {
                const std::string spelled = CxxReferenceParameterSpelling(candidate, i);
                std::string element;
                std::string extentText;
                const bool parsed = CxxArrayReferenceParameter(spelled, element, extentText);
                const auto extent = FixedCxxArrayReferenceExtent(spelled);
                auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                const auto length = arg.IsStringLiteral && literal != nullptr
                    ? stringLiteralLenByPtr.find(literal) : stringLiteralLenByPtr.end();
                if (parsed && extent && length != stringLiteralLenByPtr.end() && length->second >= 0)
                {
                    const std::string declared = spelled.substr(0, spelled.find("(&"));
                    const bool constElement = declared.starts_with("const ")
                        || declared.find(" const") != std::string::npos;
                    const bool binds = element == "char" && constElement
                        && spelled.find("(&&)[") == std::string::npos
                        && *extent == static_cast<uint64_t>(length->second) + 1;
                    out.rank = binds ? 0 : kCxxNonViableRank;
                    out.cxxViable = binds;
                    out.from = "char";
                    continue;
                }
                const bool nullConstant = IsCxxNullTypedArgument(arg) || IsNullPointerConstantArgument(arg, true);
                const bool namedPointer = arg.TypeAndValue.Pointer && !arg.IsStringLiteral
                    && arg.Storage != nullptr && !arg.IsRvalue;
                if (nullConstant || namedPointer)
                {
                    out.rank = kCxxNonViableRank;
                    out.cxxViable = false;
                    out.from = nullConstant ? "nullptr" : "pointer";
                    continue;
                }
            }
            if (candidate.IsCxx)
            {
                const CxxPointerArgumentFit pointerFit = ClassifyCxxPointerArgument(
                    arg, CxxReferenceParameterSpelling(candidate, i));
                if (pointerFit.kind == CxxPointerArgumentFit::Kind::NotViable)
                {
                    out.rank = kCxxNonViableRank;
                    out.cxxViable = false;
                    continue;
                }
                out.functionValueUnproven = pointerFit.kind == CxxPointerArgumentFit::Kind::Unranked
                    && pointerFit.erasedSignature;
                out.functionValueExact = pointerFit.kind == CxxPointerArgumentFit::Kind::Viable
                    && pointerFit.rank == 0;
                out.functionValueUnranked = pointerFit.kind == CxxPointerArgumentFit::Kind::Unranked;
                if (pointerFit.kind == CxxPointerArgumentFit::Kind::Viable && pointerFit.rank == 0
                    && CxxSpellingIsFunctionReference(CxxReferenceParameterSpelling(candidate, i)))
                {
                    out.rank = 0;
                    out.cxxViable = true;
                    continue;
                }
            }
            if (candidate.IsCxx && param.IsRvalueRef && param.Pointer && param.ElemPointer
                && arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr)
            {
                const TypeAndValue& got = arg.TypeAndValue;
                const std::string gotName = got.TypeName.empty()
                    ? arg.InferSourceTypeName : got.TypeName;
                const bool exactShape = got.Pointer
                    && got.ValuePointerDepth() == param.ValuePointerDepth()
                    && !gotName.empty()
                    && ResolveTypeAlias(gotName) == ResolveTypeAlias(param.TypeName);
                const auto constRelation = CxxCandidatePointeeConstRelation(candidate, i, arg, param);
                out.rank = exactShape && constRelation != CxxPointeeConstRelation::Drops
                    ? (constRelation == CxxPointeeConstRelation::Adds ? 1 : 0)
                    : kCxxNonViableRank;
                out.cxxViable = out.rank != kCxxNonViableRank;
                out.from = gotName;
                continue;
            }
            if (candidate.IsCxx && param.IsCxxRefToPointer
                && arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr)
            {
                const TypeAndValue& got = arg.TypeAndValue;
                const std::string gotName = got.TypeName.empty()
                    ? arg.InferSourceTypeName : got.TypeName;
                const bool exactPointerType = got.Pointer
                    && got.ValuePointerDepth() == param.ValuePointerDepth()
                    && got.ElemPointer == param.ElemPointer
                    && ResolveTypeAlias(gotName) == ResolveTypeAlias(param.TypeName);
                const bool voidPointerConversion = got.Pointer && !got.IsFunctionPointer
                    && param.ValuePointerDepth() == 1 && param.TypeName == "void";
                const bool rvalue = IsCxxRvalueReferenceArgument(arg);
                const bool refCategoryMatches = exactPointerType
                    ? (param.IsRvalueRef ? rvalue : (!rvalue || param.CxxConstRef()))
                    : (param.IsRvalueRef || param.CxxConstRef());
                const auto constRelation = CxxCandidatePointeeConstRelation(
                    candidate, i, arg, param);
                const bool rankedMultiLevelPointer = got.Pointer && param.Pointer
                    && got.ValuePointerDepth() > 1
                    && got.ValuePointerDepth() == param.ValuePointerDepth()
                    && !IsCxxRecord(gotName) && !IsCxxRecord(param.TypeName)
                    && ResolveTypeAlias(gotName) == ResolveTypeAlias(param.TypeName);
                const bool innerConstMismatch = constRelation == CxxPointeeConstRelation::Drops
                    || (constRelation == CxxPointeeConstRelation::Adds && got.ElemPointer
                        && !rankedMultiLevelPointer);
                if ((exactPointerType || voidPointerConversion) && refCategoryMatches
                    && !innerConstMismatch)
                {
                    out.rank = exactPointerType
                        ? (constRelation == CxxPointeeConstRelation::Adds ? 1 : 0) : 2;
                    out.cxxViable = true;
                    out.from = gotName;
                    if (exactPointerType && param.ValuePointerDepth() > 0)
                    {
                        const uint32_t sourceMask = got.PointeeConstMask()
                            | (CxxArgumentPointeeConst(arg) ? 1 : 0);
                        uint32_t targetMask = param.PointeeConstMask();
                        const std::string spelling = CxxReferenceParameterSpelling(candidate, i);
                        if (!spelling.empty() && spelling.find_first_of("()[]&") == std::string::npos)
                            targetMask = CxxSpellingPointeeConstMask(
                                spelling, param.ValuePointerDepth());
                        out.cvBase = param.TypeName;
                        out.cv = (targetMask & ~sourceMask)
                            | (param.IsCxxRefToPointer ? kCvPointerRef
                                | (param.CxxConstRef() ? kCvReferentConst : 0) : 0);
                    }
                }
                else
                {
                    out.rank = kCxxNonViableRank;
                    out.from = gotName;
                }
                continue;
            }
            if (candidate.IsCxx && !(candidate.IsMethod && i == 0)
                && param.Pointer && !param.IsFunctionPointer
                && (!param.IsAlias || param.IsCxxRefToPointer)
                && !param.IsArrayView && !param.IsCxxNullptrT
                && arg.TypeAndValue.Pointer
                && arg.TypeAndValue.ValuePointerDepth() == param.ValuePointerDepth()
                && ResolveTypeAlias(MultiLevelPointerArgumentTypeName(arg, param))
                    == ResolveTypeAlias(param.TypeName))
            {
                const bool pointerReference = param.IsCxxRefToPointer;
                const bool pointerLvalue = arg.Storage != nullptr && !arg.IsRvalue
                    && !IsCxxRvalueReferenceArgument(arg);
                const uint32_t sourceMask = arg.TypeAndValue.PointeeConstMask()
                    | (CxxArgumentPointeeConst(arg) ? 1 : 0);
                uint32_t targetMask = param.PointeeConstMask();
                const std::string spelling = CxxReferenceParameterSpelling(candidate, i);
                if (!spelling.empty() && spelling.find_first_of("()[]&") == std::string::npos)
                    targetMask = CxxSpellingPointeeConstMask(
                        spelling, param.ValuePointerDepth());
                const bool dropsConst = (sourceMask & targetMask) != sourceMask;
                const bool cannotBindRef = pointerReference && !param.CxxConstRef()
                    && !param.IsRvalueRef && !pointerLvalue;
                // Class values also carry Pointer: only a real pointer parameter takes the new ranks.
                const bool pointerValued = param.ValuePointerDepth() >= 1;
                // An rvalue reference never binds an lvalue pointer.
                const bool rvalueRefToLvalue = pointerValued && param.IsRvalueRef && pointerLvalue;
                if (dropsConst || cannotBindRef || rvalueRefToLvalue)
                    out.rank = kCxxNonViableRank;
                else if (pointerValued)
                {
                    // Added pointee const is a qualification conversion: Exact Match rank with
                    // the cv tie-break, as the by-value single-level path ranks it.
                    out.rank = 0;
                    out.cvBase = param.TypeName;
                    out.cv = (targetMask & ~sourceMask)
                        | (pointerReference ? kCvPointerRef
                                            | (param.CxxConstRef() ? kCvReferentConst : 0) : 0);
                    out.cxxViable = true;
                    const bool namesCvr = CxxDeepPointerNamesCvrQualifier(arg.TypeAndValue, param, spelling);
                    const bool bothNameCvr = CxxDeepPointerBothNameCvr(arg.TypeAndValue, param, spelling);
                    // A depth-2 void source may be the void** carrier of a too-deep result: master's path.
                    const bool voidCarrier = param.ValuePointerDepth() == 2
                        && (arg.TypeAndValue.TypeName == "void"
                            || (arg.TypeAndValue.TypeName.empty() && arg.InferSourceTypeName == "void"));
                    out.deepPointerExact = param.ValuePointerDepth() >= 2 && !voidCarrier
                        && ((targetMask == sourceMask && (!namesCvr || bothNameCvr))
                            || IsCxxDeepQualificationConversion(arg.TypeAndValue, sourceMask, param, spelling));
                    // Depth >= 3: an arm naming cvr only on one side loses to the arm matching the source.
                    if (param.ValuePointerDepth() >= 3 && targetMask == sourceMask && namesCvr && !bothNameCvr
                        && !out.deepPointerExact)
                        out.rank = 1;
                }
                else
                {
                    out.rank = sourceMask == targetMask ? 0 : 1;
                    out.cvBase = param.TypeName;
                    out.cv = targetMask;
                    out.cxxViable = true;
                }
                out.from = PointerArgumentTypeName(arg, param);
                continue;
            }
            if (candidate.IsCxx && param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && !param.IsCxxRefToPointer && param.ValuePointerDepth() == 1
                && param.TypeName == "void" && !param.IsCxxNullptrT
                && arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr
                && arg.TypeAndValue.Pointer && arg.TypeAndValue.ValuePointerDepth() >= 2
                && !arg.TypeAndValue.IsFunctionPointer)
            {
                out.rank = 2;
                out.cxxViable = true;
                out.from = arg.TypeAndValue.TypeName;
                out.toClass = "void";
                continue;
            }
            if (candidate.IsCxx && param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && !param.IsCxxRefToPointer && param.ValuePointerDepth() >= 2
                && arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr)
            {
                const TypeAndValue& got = arg.TypeAndValue;
                const std::string gotName = got.TypeName.empty()
                    ? arg.InferSourceTypeName : got.TypeName;
                const bool exactPointerType = got.Pointer
                    && got.ValuePointerDepth() == param.ValuePointerDepth()
                    && got.ElemPointer == param.ElemPointer
                    && ResolveTypeAlias(gotName) == ResolveTypeAlias(param.TypeName);
                const auto constRelation = CxxCandidatePointeeConstRelation(
                    candidate, i, arg, param);
                const bool rankedMultiLevelPointer = got.Pointer && param.Pointer
                    && got.ValuePointerDepth() > 1
                    && got.ValuePointerDepth() == param.ValuePointerDepth()
                    && !IsCxxRecord(gotName) && !IsCxxRecord(param.TypeName)
                    && ResolveTypeAlias(gotName) == ResolveTypeAlias(param.TypeName);
                const bool innerConstMismatch = constRelation == CxxPointeeConstRelation::Drops
                    || (constRelation == CxxPointeeConstRelation::Adds && got.ElemPointer
                        && !rankedMultiLevelPointer);
                if (exactPointerType && !innerConstMismatch)
                {
                    out.rank = constRelation == CxxPointeeConstRelation::Adds ? 1 : 0;
                    out.cxxViable = true;
                    out.from = gotName;
                    out.cvBase = param.TypeName;
                    uint32_t sourceMask = got.PointeeConstMask()
                        | (CxxArgumentPointeeConst(arg) ? 1 : 0);
                    uint32_t targetMask = param.PointeeConstMask();
                    const std::string spelling = CxxReferenceParameterSpelling(candidate, i);
                    if (!spelling.empty() && spelling.find_first_of("()[]&") == std::string::npos)
                        targetMask = CxxSpellingPointeeConstMask(
                            spelling, param.ValuePointerDepth());
                    out.cv = (targetMask & ~sourceMask);
                }
                else
                {
                    out.rank = kCxxNonViableRank;
                    out.from = gotName;
                }
                continue;
            }
            // Rank the implicit object parameter for imported C++ members.
            const bool memberWrapper = candidate.IsCxx
                && candidate.UniqueName.starts_with("__cflat_udc_") && param.VariableName == "this";
            if ((candidate.IsMethod || memberWrapper) && i == 0
                && (param.VariableName.ends_with("__") || (candidate.IsCxx && param.VariableName == "this")))
            {
                // Judged for a receiver of the member's class or of a class derived from it; a
                // default-argument wrapper carries its declaration's qualifiers.
                const std::string& receiver = arg.TypeAndValue.TypeName;
                if (receiver == param.TypeName
                    || (IsCxxRecord(receiver) && IsCxxRecord(param.TypeName)
                        && IsCxxBaseOf(param.TypeName, receiver)))
                {
                    const int memberCv = CxxMemberCv(candidate);
                    const int receiverCv = CxxReceiverCv(arg);
                    out.rank = -2;
                    out.second = memberCv;
                    out.objectRef = candidate.CxxRefQualifier;
                    out.objectIsRvalue = IsCxxObjectRvalue(arg);
                    out.from = param.TypeName;
                    // An inherited member's object is a derived-to-base conversion (clang's
                    // Conversion rank), so the comparator ranks it below an exact receiver.
                    const std::string inheritedOwner = CxxInheritedMemberOwner(receiver, candidate);
                    if (!inheritedOwner.empty() && inheritedOwner != param.TypeName)
                    {
                        out.toClass = inheritedOwner;
                        if (CxxBaseSubobjectCount(receiver, inheritedOwner) > 1)
                        {
                            out.rank = kCxxNonViableRank;
                            out.cxxViable = false;
                        }
                    }
                    out.implicitObjectCvNonViable = (receiverCv & ~memberCv) != 0;
                    if (out.implicitObjectCvNonViable)
                    {
                        out.rank = kCxxNonViableRank;
                        out.cxxViable = false;
                    }
                    else if (out.rank != kCxxNonViableRank)
                        out.cxxViable = true;
                }
                continue;
            }
            const bool fixedArrayArgument = candidate.IsCxx
                && !arg.TypeAndValue.IsArrayView
                && (arg.TypeAndValue.ConstArraySize > 0
                    || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType));
            if (fixedArrayArgument && !param.Pointer && param.ConstArraySize == 0
                && param.TypeName != "bool" && !IsCxxRecord(param.TypeName))
            {
                // A fixed array cannot decay to a scalar; a class parameter may use a converting ctor.
                out.rank = kCxxNonViableRank;
                out.from = arg.TypeAndValue.TypeName;
                continue;
            }
            // `nullptr` / std::nullptr_t: identity at a std::nullptr_t parameter, else a null pointer
            // conversion (rank 2) at ANY pointer shape, function and multi-level pointers included.
            const bool cxxPointerShaped = (param.Pointer || param.IsFunctionPointer)
                && !param.IsAlias && !param.IsRvalueRef && !param.IsArrayView && !param.IsInterface
                && !param.IsCxxRefToPointer
                && CxxSpellingHasPointerTarget(CxxReferenceParameterSpelling(candidate, i))
                && !CxxArrayReferenceSpelling(candidate, i)
                && (!IsCxxReferenceParameter(candidate, i)
                    || CxxReferenceAllowsNullPointerConversion(
                        param, CxxReferenceParameterSpelling(candidate, i)))
                && (candidate.IsCxx || (!param.ElemPointer && !param.IsFunctionPointer
                                        && param.PointerDepth <= 1));
            if (cxxPointerShaped && IsCxxNullTypedArgument(arg))
            {
                const bool nullptrParam = param.IsCxxNullptrT
                    || CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i));
                out.rank = nullptrParam ? 0 : 2;
                out.cxxViable = true;
                out.from = "nullptr";
                continue;
            }
            // A C++ `T* const&` binds a pointer rvalue through a temporary; the by-value twin ties.
            if (candidate.IsCxx && !(candidate.IsMethod && i == 0) && param.IsCxxRefToPointer
                && CxxConstPointerReferenceRvalueRank(
                    param, CxxReferenceParameterSpelling(candidate, i),
                    IsCxxNullTypedArgument(arg) || IsNullPointerConstantArgument(arg, true),
                    arg.IsStringLiteral, out))
                continue;
            // Literal 0 is a null pointer constant: a standard conversion (rank 2), so it outranks
            // the user-defined class conversion a converting ctor offers.
            if (cxxPointerShaped && candidate.IsCxx && !CxxArrayReferenceSpelling(candidate, i)
                && IsNullPointerConstantArgument(arg, true))
            {
                out.rank = 2;
                out.cxxViable = true;
                out.from = "0";
                continue;
            }
            // A pointer argument to a single-level pointer parameter: identity or qualification
            // (exact match), derived-to-base or to `void*` (conversion). Anything else unjudged.
            if (param.Pointer && !param.IsAlias && !param.IsRvalueRef && !param.ElemPointer
                && !param.IsArrayView && !param.IsFunctionPointer && !param.IsInterface
                && !param.IsCxxRefToPointer && param.PointerDepth <= 1)
            {
                // Class value to a C++ pointer parameter via `operator T*()`: one user-defined sequence.
                // No such (or an ambiguous) operator leaves the candidate non-viable.
                if (!arg.TypeAndValue.Pointer && IsCxxRecord(arg.TypeAndValue.TypeName)
                    && (IsCxxRecord(param.TypeName)
                        || (IsPrimitiveTypeName(param.TypeName) && param.TypeName != "void"))
                    && !(candidate.IsMethod && i == 0) && !fixedArrayArgument
                    && !arg.TypeAndValue.IsArrayView && !arg.TypeAndValue.ElemPointer
                    && arg.TypeAndValue.ConstArraySize == 0 && !arg.IsStringLiteral)
                {
                    bool needsStandard = false;
                    bool ambiguous = false;
                    std::vector<std::string> ambiguousOperators;
                    const std::string op = CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param,
                        false, &needsStandard, &ambiguous, &ambiguousOperators, &arg.TypeAndValue);
                    if (op.empty())
                    {
                        out.rank = kCxxNonViableRank;
                        out.from = arg.TypeAndValue.TypeName;
                        continue;
                    }
                    out.rank = 3;
                    out.cxxViable = true;
                    out.userFunction = op;
                    out.second = needsStandard ? 2 : 0;
                    continue;
                }
                TypeAndValue pt = arg.TypeAndValue;
                if (fixedArrayArgument)
                {
                    pt.PointerDepth = pt.PointerDepth > 0 ? pt.PointerDepth + 1
                        : (pt.Pointer ? 2 : 1);
                    pt.ElemPointer = pt.ElemPointer || pt.Pointer;
                    pt.Pointer = true;
                    pt.ConstArraySize = 0;
                    pt.ConstInnerDimensions.clear();
                }
                if (fixedArrayArgument && candidate.IsCxx && param.Pointer
                    && !param.IsAlias && !param.IsRvalueRef && !param.IsCxxRefToPointer
                    && !param.ElemPointer && !param.IsFunctionPointer
                    && param.ValuePointerDepth() == 1 && param.TypeName == "void")
                {
                    const std::string spelling = CxxReferenceParameterSpelling(candidate, i);
                    const uint32_t sourceMask = arg.TypeAndValue.PointeeConst()
                        || CxxArgumentPointeeConst(arg) ? 1u : 0u;
                    const uint32_t targetMask = param.PointeeConstMask()
                        | CxxSpellingPointeeConstMask(spelling, 1);
                    out.rank = (sourceMask & 1u) != 0 && (targetMask & 1u) == 0
                        ? kCxxNonViableRank : 2;
                    out.cxxViable = out.rank != kCxxNonViableRank;
                    out.from = arg.TypeAndValue.TypeName.empty()
                        ? arg.InferSourceTypeName : arg.TypeAndValue.TypeName;
                    out.toClass = "void";
                    out.cvBase = "void";
                    out.cv = static_cast<int>(targetMask & 1u);
                    continue;
                }
                // A narrow string literal is `const char[N]`: `const char*` is its identity after
                // array-to-pointer; `char*` is non-viable (accepted only when no candidate is viable, as clang).
                if (arg.IsStringLiteral)
                {
                    if (CxxArrayReferenceSpelling(candidate, i))
                    {
                        const auto declaredExtent = FixedCxxArrayReferenceExtent(
                            CxxReferenceParameterSpelling(candidate, i));
                        auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                        const auto actualLength = stringLiteralLenByPtr.find(literal);
                        if (declaredExtent && actualLength != stringLiteralLenByPtr.end()
                            && actualLength->second >= 0
                            && *declaredExtent != static_cast<uint64_t>(actualLength->second) + 1)
                        {
                            out.rank = kCxxNonViableRank;
                            out.from = "char";
                            continue;
                        }
                    }
                    if (param.TypeName == "char")
                    {
                        const std::string parameterSpelling = CxxReferenceParameterSpelling(candidate, i);
                        const bool targetPointeeConst = param.PointeeConstBit()
                            || parameterSpelling.rfind("const ", 0) == 0;
                        if (!targetPointeeConst)
                        {
                            out.rank = kCxxNonViableRank;
                            out.from = "char";
                            continue;
                        }
                        out.rank = 0;
                        out.cvBase = "char";
                        out.cv = 0;
                        out.cxxViable = true;
                        out.from = "char";
                    }
                    else if (param.TypeName == "void")
                    {
                        if (param.IsCxxNullptrT
                            || CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i)))
                        {
                            out.rank = kCxxNonViableRank;
                            out.from = "char";
                            continue;
                        }
                        if (CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) == 0)
                        {
                            out.rank = 2;
                            out.cxxViable = true;
                            out.from = "char";
                            out.toClass = "void";
                        }
                        else
                        {
                            out.rank = kCxxNonViableRank;
                            out.from = "char";
                        }
                    }
                    else
                    {
                        out.rank = kCxxNonViableRank;
                        out.from = "char";
                    }
                    continue;
                }
                // A primitive pointee is recorded only as the declared source name.
                const std::string pointee = CanonicalPrimitiveTypeName(
                    !pt.TypeName.empty() ? pt.TypeName : arg.InferSourceTypeName);
                if (pt.Pointer && !pt.ElemPointer && pt.PointerDepth == 1
                    && pointee == "void" && param.TypeName == "void"
                    && !param.IsCxxNullptrT
                    && !CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i)))
                {
                    out.rank = 0;
                    out.cvBase = "void";
                    out.cv = CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) == 0 ? 1 : 0;
                    out.cxxViable = true;
                    out.from = "void";
                    continue;
                }
                if (pt.Pointer && !pt.ElemPointer && pt.PointerDepth == 1
                    && pointee == "void" && param.TypeName != "void"
                    && !param.TypeName.empty() && !IsNullPointerConstantArgument(arg, candidate.IsCxx))
                {
                    out.rank = kCxxNonViableRank;
                    out.from = "void";
                    continue;
                }
                if (!pt.Pointer || pt.ElemPointer || pt.IsArrayView || pt.ConstArraySize > 0
                    || pt.IsFunctionPointer || pt.IsInterface || pt.PointerDepth > 1
                    || param.TypeName.empty() || pointee == "void"
                    || IsNullPointerConstantArgument(arg, candidate.IsCxx))
                    continue;
                if (IsCxxRecord(pt.TypeName) && IsCxxRecord(param.TypeName)
                    && (pt.TypeName == param.TypeName
                        || IsCxxBaseOf(param.TypeName, pt.TypeName)
                        || IsCxxDerivedToClangBasePointer(pt, param)))
                {
                    const bool derivedToBase = pt.TypeName != param.TypeName;
                    // Pointee const from the value's type or its provenance (a native declared slot, a cast).
                    const bool sourcePointeeConst = pt.PointeeConstBit() || CxxArgumentPointeeConst(arg);
                    const bool addsOrDropsPointeeConst = sourcePointeeConst != param.PointeeConstBit();
                    // Dropping pointee const is not viable in C++; ranked only so a lone such
                    // candidate reaches the lowering diagnostic that refuses it.
                    const bool dropsPointeeConst = sourcePointeeConst && !param.PointeeConstBit();
                    out.rank = dropsPointeeConst
                        ? 2 : (derivedToBase ? 2 : (addsOrDropsPointeeConst ? 1 : 0));
                    // An added const on a derived-to-base conversion stays Conversion rank
                    // ([over.ics.scs]); it only loses the 3.2.5 tie-break to the unqualified base.
                    if (derivedToBase && !dropsPointeeConst)
                    {
                        out.cvBase = param.TypeName;
                        out.cv = addsOrDropsPointeeConst ? 1 : 0;
                    }
                    out.cxxViable = pt.PointerDepth == 1 && !dropsPointeeConst;
                    out.from = pt.TypeName;
                    out.toClass = param.TypeName;
                    continue;
                }
                if (pointee.empty())
                    continue;
                if (IsCxxReferenceParameter(candidate, i)
                    && param.TypeName == "bool"
                    && CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) == 0)
                {
                    out.rank = 2;
                    out.boolConversion = true;
                    out.cxxViable = true;
                    out.from = pointee;
                    continue;
                }
                if (pointee == CanonicalPrimitiveTypeName(param.TypeName))
                {
                    const std::string parameterSpelling = CxxReferenceParameterSpelling(candidate, i);
                    const bool targetPointeeConst = param.PointeeConstBit()
                        || parameterSpelling.rfind("const ", 0) == 0;
                    const bool sourcePointeeConst = pt.PointeeConstBit() || CxxArgumentPointeeConst(arg);
                    const bool dropsPointeeConst = candidate.IsCxx && sourcePointeeConst && !targetPointeeConst;
                    out.rank = dropsPointeeConst ? kCxxNonViableRank : 0;
                    out.cvBase = pointee;
                    out.cv = targetPointeeConst && !sourcePointeeConst ? 1 : 0;
                    out.cxxViable = pt.PointerDepth == 1 && !dropsPointeeConst;
                    out.from = pointee;
                    continue;
                }
                else if (primitiveWidth(pointee) > 0 && primitiveWidth(param.TypeName) > 0
                         && primitiveWidth(pointee) != primitiveWidth(param.TypeName))
                {
                    out.rank = kCxxNonViableRank;
                    out.from = pointee;
                    out.cxxViable = false;
                    continue;
                }
                else if (param.TypeName == "void")
                {
                    if (param.IsCxxNullptrT
                        || CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i)))
                    {
                        out.rank = kCxxNonViableRank;
                        out.from = pointee;
                        continue;
                    }
                    out.rank = 2;
                }
                else if (IsCxxRecord(pointee) && IsCxxRecord(param.TypeName)
                         && IsCxxBaseOf(param.TypeName, pointee))
                    out.rank = 2;
                else
                    continue;
                // Qualification rides on any pointer sequence: 3.2.5 compares T* against const T*
                // for identity and for void* / derived-to-base conversions alike.
                if (out.rank == 2)
                {
                    out.toClass = param.TypeName;
                    out.cvBase = param.TypeName;
                    out.cv = CxxReferenceParameterSpelling(candidate, i).rfind("const ", 0) == 0 ? 1 : 0;
                }
                // C++ viability needs the recorded single level; CFlat's own match proved the rest.
                out.cxxViable = pt.PointerDepth == 1;
                out.from = pointee;
                continue;
            }
            // Pointer-to-bool ranks below every other standard conversion ([over.ics.rank]); a stored
            // `function<>` (thin C pointer) keeps its pointer type in OriginalArgumentType.
            const TypeAndValue& boolFunctionArg = arg.HasOriginalArgumentType
                ? arg.OriginalArgumentType : arg.TypeAndValue;
            if (candidate.IsCxx && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && param.TypeName == "bool" && !IsCxxNullTypedArgument(arg)
                && !IsNullPointerConstantArgument(arg, candidate.IsCxx)
                && (arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer
                    || arg.TypeAndValue.IsFunctionPointer
                    || (boolFunctionArg.IsFunctionPointer && boolFunctionArg.IsThinFnPtr())
                    || llvm::isa_and_nonnull<llvm::Function>(arg.Primary) || arg.IsStringLiteral
                    || fixedArrayArgument))
            {
                out.rank = 2;
                out.boolConversion = true;
                out.cxxViable = true;
                out.from = arg.TypeAndValue.TypeName;
                continue;
            }
            const TypeAndValue& functionPointerArgument = arg.HasOriginalArgumentType
                ? arg.OriginalArgumentType : arg.TypeAndValue;
            if (candidate.IsCxx && functionPointerArgument.IsFunctionPointer && param.IsFunctionPointer
                && (param.IsAlias || param.IsRvalueRef || param.CxxConstRef())
                && functionPointerArgument.IsThinFnPtr() && param.IsThinFnPtr())
            {
                const bool reference = param.IsAlias || param.IsRvalueRef;
                const bool rvalue = IsCxxRvalueReferenceArgument(arg);
                const std::string referenceSpelling = CxxReferenceParameterSpelling(candidate, i);
                const bool referenceCvKnown = !reference
                    || referenceCvIsKnown(candidate, i, referenceSpelling);
                const int targetCv = spellingCv(referenceSpelling)
                    | (param.CxxConstRef() ? 1 : 0);
                TypeAndValue sourceReferent = functionPointerArgument;
                sourceReferent.DropCxxRef();
                sourceReferent.Pointer = false;
                sourceReferent.ElemPointer = false;
                sourceReferent.PointerDepth = 0;
                sourceReferent.IsAlias = false;
                sourceReferent.IsRvalueRef = false;
                TypeAndValue targetReferent = param;
                targetReferent.DropCxxRef();
                targetReferent.Pointer = false;
                targetReferent.ElemPointer = false;
                targetReferent.PointerDepth = 0;
                targetReferent.IsAlias = false;
                targetReferent.IsRvalueRef = false;
                const std::string sourceIdentity = sourceReferent.ToUniqueString(*this);
                const std::string targetIdentity = targetReferent.ToUniqueString(*this);
                bool nonViable = FuncPtrSignaturesProvablyDiffer(functionPointerArgument, param)
                    || (reference && referenceCvKnown
                        && CxxReferenceDropsCv(CxxReceiverCv(arg), targetCv))
                    || (param.IsRvalueRef && !rvalue)
                    || (param.IsAlias && !param.CxxConstRef() && rvalue);
                out.rank = nonViable ? kCxxNonViableRank : 0;
                out.cxxViable = !nonViable;
                out.from = sourceIdentity;
                if (reference)
                {
                    out.cvBase = sourceIdentity;
                    out.cv = targetCv;
                    out.refTarget = targetIdentity;
                    out.refBind = param.IsRvalueRef ? 1 : (targetCv & 1) != 0 ? 2 : 0;
                }
                continue;
            }
            // A C++ reference parameter is an address-passed alias; only its referent is ranked.
            const bool reference = param.IsAlias || param.IsRvalueRef;
            /*
             * CXXCALL7: a C++ class reaching a by-value enum through `operator E()` / `operator const E&()`
             * is a user-defined sequence whose second conversion is the identity ([over.ics.rank] 3.3:
             * it beats the same conversion function's promotion to an `int` sibling).
             */
            if (!reference && !param.Pointer && !param.ElemPointer && candidate.IsCxx && !(candidate.IsMethod && i == 0)
                && (param.IsScopedEnum || enumBackingTypes.count(param.TypeName) != 0
                    || IsScopedEnumTypeName(param.TypeName))
                && !arg.TypeAndValue.Pointer && !arg.TypeAndValue.ElemPointer && !arg.TypeAndValue.IsArrayView
                && arg.TypeAndValue.ConstArraySize == 0 && IsCxxRecord(arg.TypeAndValue.TypeName))
            {
                bool needsStandard = false;
                bool ambiguous = false;
                std::vector<std::string> ambiguousOperators;
                const std::string op = CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param, false, &needsStandard,
                                                               &ambiguous, &ambiguousOperators, &arg.TypeAndValue);
                if (!ambiguous && !op.empty() && !needsStandard)
                {
                    out.rank = 3;
                    out.cxxViable = true;
                    out.userFunction = op;
                    out.second = 0;
                    out.from = arg.TypeAndValue.TypeName;
                }
                continue;
            }
            if ((param.Pointer && !reference) || param.ElemPointer || param.IsArrayView || param.ConstArraySize > 0
                || param.IsSimd || param.IsFunctionPointer || param.IsInterface
                || param.IsCxxRefToPointer || param.IsScopedEnum
                || enumBackingTypes.count(param.TypeName) != 0 || IsScopedEnumTypeName(param.TypeName))
                continue;
            const std::string referenceSpelling = CxxReferenceParameterSpelling(candidate, i);
            const bool referenceCvKnown = !reference
                || referenceCvIsKnown(candidate, i, referenceSpelling);
            const int referenceCv = spellingCv(referenceSpelling)
                | (param.CxxConstRef() || param.PointeeConstBit() ? 1 : 0)
                | (param.IsCxxPointeeVolatile ? 2 : 0);
            const bool constReference = reference && !param.IsRvalueRef
                && (referenceCv & 1) != 0;

            const TypeAndValue& at = arg.TypeAndValue;
            const size_t paramIndex = i;
            const size_t sourceTemplate = at.TypeName.find('$');
            const size_t targetTemplate = param.TypeName.find('$');
            const bool bothTemplateSpecializations = sourceTemplate != std::string::npos
                && targetTemplate != std::string::npos;
            const bool cxxByValueParam = candidate.IsCxx
                && ((paramIndex < candidate.Recipe.paramSlots.size()
                     && candidate.Recipe.paramSlots[paramIndex].kind == AbiSlot::ByVal)
                    || (allowTemplateClassConversion && bothTemplateSpecializations
                        && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                        && IsCxxRecord(param.TypeName)));
            const bool cxxIndirectValueParam = candidate.IsCxx
                && candidate.CxxAbi.valid
                && paramIndex < candidate.CxxAbi.params.size()
                && candidate.CxxAbi.params[paramIndex].kind == cflat_cinterop::RawAbiSlot::Indirect;
            // An rvalue reference is not IsAlias (CInterop 4176): a prvalue of the derived class binds the
            // base reference by the same derived-to-base conversion as a const lvalue reference.
            TypeAndValue baseTarget = param;
            if (param.IsRvalueRef && param.Pointer && !param.ElemPointer)
                baseTarget.IsAlias = IsCxxRvalueReferenceArgument(arg);
            if (IsCxxRecord(at.TypeName) && IsCxxDerivedToBaseValue(at, baseTarget, nullptr))
            {
                const bool rejectsCv = CxxRvalueReferenceDropsObjectCv(candidate, i, arg);
                out.rank = rejectsCv ? kCxxNonViableRank : 2;
                out.cxxViable = !rejectsCv;
                out.from = at.TypeName;
                out.toClass = param.TypeName;
                if (reference) out.derivedRefBind = param.IsRvalueRef ? 1 : 2;
                if (reference)
                {
                    out.cvBase = param.TypeName;
                    out.cv = referenceCv;
                    out.refTarget = param.TypeName;
                    out.refBind = param.IsRvalueRef ? 1 : constReference ? 2 : 0;
                }
                continue;
            }
            if (IsCxxRecord(param.TypeName)
                && CanImplicitlyConstructCxxClass(arg, param,
                                                  cxxByValueParam || cxxIndirectValueParam,
                                                  allowTemplateClassConversion))
            {
                out.rank = 3;
                out.cxxViable = true;
                out.from = argumentIdentity(arg);
                if (reference)
                {
                    out.refTarget = param.TypeName;
                    out.refBind = param.IsRvalueRef ? 1 : constReference ? 2 : 0;
                }
                if (((!reference && !param.Pointer) || constReference) && !at.Pointer
                    && IsCxxRecord(at.TypeName))
                    out.ambiguousOperators = CxxClassConversionTies(at.TypeName, param.TypeName,
                                                                  at.IsConstObject() || at.CxxConstRef());
                if (out.ambiguousOperators.empty())
                    out.userFunction = classConversionOperator(arg, param, out.second);
                continue;
            }
            // A reference conversion operator (`operator X&()` / `operator X&&()`, own or from a
            // public base) binds its result directly: one user-defined sequence, ranked by binding.
            if (candidate.IsCxx && reference && IsCxxRecord(param.TypeName) && !at.Pointer
                && !at.ElemPointer && IsCxxRecord(at.TypeName) && at.TypeName != param.TypeName
                && !param.IsCxxRefToPointer && !param.ElemPointer
                && !(candidate.IsMethod && i == 0))
            {
                bool needsStandard = false;
                bool ambiguous = false;
                std::vector<std::string> ambiguousOperators;
                const std::string op = CxxConversionOperatorTo(at.TypeName, param, false,
                    &needsStandard, &ambiguous, &ambiguousOperators, &at);
                if (!op.empty() || ambiguous)
                {
                    out.rank = 3;
                    out.cxxViable = true;
                    out.from = argumentIdentity(arg);
                    out.userFunction = op;
                    out.second = needsStandard ? 2 : 0;
                    out.ambiguousOperators = std::move(ambiguousOperators);
                    out.cvBase = param.TypeName;
                    out.cv = referenceCv;
                    out.refTarget = param.TypeName;
                    out.refBind = param.IsRvalueRef ? 1 : constReference ? 2 : 0;
                    continue;
                }
            }
            // CVAMB: a by-value class parameter that only a class conversion operator reaches is a
            // user-defined sequence like a `const T&` one; clang copy-initializes it (lazy, cached).
            if (candidate.IsCxx && IsCxxRecord(param.TypeName) && !reference && !param.Pointer
                && !at.Pointer && IsCxxRecord(at.TypeName) && at.TypeName != param.TypeName
                && HasImplicitClassConversionOperator(at.TypeName))
            {
                out.ambiguousOperators = CxxClassConversionTies(at.TypeName, param.TypeName,
                                                                  at.IsConstObject() || at.CxxConstRef());
                const std::string function = out.ambiguousOperators.empty()
                    ? classConversionOperator(arg, param, out.second) : std::string();
                std::string wrapperName;
                std::string wrapperError;
                if ((!function.empty() || !out.ambiguousOperators.empty())
                    && RequestCxxVariadicConstructor(param.TypeName, { arg }, wrapperName, wrapperError,
                                                     /*copyInit*/ true))
                {
                    out.rank = 3;
                    out.cxxViable = true;
                    out.from = argumentIdentity(arg);
                    out.userFunction = function;
                    continue;
                }
                out.ambiguousOperators.clear();
            }
            // nullptr has no class identity to bind through a reference directly. If the class
            // has a converting constructor, the user-defined sequence was ranked above; otherwise
            // this candidate is non-viable even though LLVM represents nullptr as a raw pointer.
            if (candidate.IsCxx && IsCxxNullTypedArgument(arg) && reference
                && IsCxxRecord(param.TypeName))
            {
                out.rank = kCxxNonViableRank;
                out.from = "nullptr";
                continue;
            }
            // A raw pointer binds no reference except through a converting constructor (above);
            // ranking-only non-viable, so a lone such candidate keeps CFlat's fallback.
            if (candidate.IsCxx && at.Pointer && reference)
            {
                out.rank = kCxxNonViableRank;
                out.from = at.TypeName.empty() ? arg.InferSourceTypeName : at.TypeName;
                continue;
            }
            if (!at.Pointer && !at.ElemPointer && !at.TypeName.empty() && IsCxxRecord(at.TypeName))
            {
                if (param.TypeName == at.TypeName)
                {
                    // Same class: an identity binding. A reference is viable when its cv covers
                    // the source; an rvalue reference also requires an rvalue argument.
                    const int objectCv = CxxReceiverCv(arg);
                    const bool lvalueObject = arg.CxxLvalueKind == 1
                        || (arg.CxxLvalueKind == 2 && !arg.IsRvalue);
                    const bool dropsObjectCv = reference
                        && referenceCvKnown
                        && CxxReferenceDropsCv(objectCv, referenceCv);
                    const bool rvalueRefNotRvalue = param.IsRvalueRef
                        && (lvalueObject || !IsCxxRvalueReferenceArgument(arg));
                    // An rvalue binding `T&&` / `const T&&` whose cv is known is an identity
                    // conversion; 3.2.6 then prefers the less cv-qualified sibling.
                    const bool rvalueRefBinding = param.IsRvalueRef && referenceCvKnown
                        && !rvalueRefNotRvalue && !dropsObjectCv;
                    if (rvalueRefNotRvalue)
                        out.rank = kCxxNonViableRank;
                    else if (dropsObjectCv)
                        out.rank = kCxxNonViableRank;
                    else if (rvalueRefBinding || !param.IsRvalueRef)
                        out.rank = 0;
                    out.cxxViable = constReference || rvalueRefBinding;
                    if (reference)
                    {
                        out.cvBase = at.TypeName;
                        out.cv = referenceCv;
                        out.refTarget = at.TypeName;
                        out.refBind = rvalueRefBinding ? 1 : constReference ? 2 : 0;
                    }
                    continue;
                }
                // CXXCALL5: a non-const scalar `T&` binds a conversion function's exact `T&` result
                // directly, a user-defined sequence with no second conversion ([dcl.init.ref] 5.1.2).
                if (reference && !constReference && candidate.IsCxx && !param.IsRvalueRef
                    && (IsPrimitiveTypeName(param.TypeName) || enumBackingTypes.count(param.TypeName) != 0))
                {
                    // A copy: the lookup may project into functionTable, which holds `param`.
                    const TypeAndValue referenceParam = param;
                    // The object's cv picks the operator: a const object reaches only `operator const T&() const`.
                    if (std::string op = CxxConversionOperatorTo(at.TypeName, referenceParam, false, nullptr,
                                                                 nullptr, nullptr, &at); !op.empty())
                    {
                        out.rank = 3;
                        out.cxxViable = true;
                        out.from = at.TypeName;
                        out.userFunction = std::move(op);
                        out.second = 0;
                        // 3.2.6 against a `const T&` sibling bound through the same conversion function.
                        out.cvBase = out.refTarget = CanonicalPrimitiveTypeName(ResolveTypeAlias(param.TypeName));
                        out.cv = 0;
                        out.refBind = 0;
                        continue;
                    }
                }
                if (reference && !constReference)
                    continue;
                const std::string to = arithmeticName(param.TypeName);
                if (to.empty())
                    continue;
                TypeAndValue dest;
                dest.TypeName = param.TypeName;
                bool needsStandard = false;
                bool ambiguous = false;
                std::vector<std::string> ambiguousOperators;
                const std::string op = CxxConversionOperatorTo(at.TypeName, dest, false, &needsStandard,
                                                               &ambiguous, &ambiguousOperators);
                out.from = at.TypeName;
                if (ambiguous)
                {
                    // An ambiguous conversion sequence: user-defined, indistinguishable from any
                    // other user-defined sequence ([over.best.ics]/10).
                    out.rank = 3;
                    out.cxxViable = true;
                    out.ambiguousOperators = std::move(ambiguousOperators);
                }
                else if (!op.empty())
                {
                    out.rank = 3;
                    out.cxxViable = true;
                    out.userFunction = op;
                    const size_t spelled = op.rfind("operator ");
                    const std::string from = arithmeticName(op.substr(spelled + 9));
                    out.second = !needsStandard ? 0 : from.empty() ? 2 : arithmeticRank(from, to);
                    // CXXCALL5: a `const T&` binding of an exact result ties against a non-const `T&`
                    // sibling on cv alone (3.2.6), as the reference branch above records it.
                    if (constReference && !param.IsRvalueRef && !needsStandard)
                    {
                        out.cvBase = out.refTarget = CanonicalPrimitiveTypeName(ResolveTypeAlias(param.TypeName));
                        out.cv = 1;
                        out.refBind = 2;
                    }
                }
                continue;
            }

            // A scalar reference conversion is judged against the referent, not the pointer-shaped alias.
            std::string to = arithmeticName(
                CxxIntegerParameterIdentity(candidate, i, param));
            const TypeAndValue scalarReferent = ScalarArgumentReferent(param);
            const std::string sourceEnum = enumArgumentType(arg);
            if (to.empty() && scalarReferent.TypeName != "bool")
            {
                const std::string referentType = arithmeticName(scalarReferent.TypeName);
                if (constReference)
                    to = referentType;
                else if (reference && !param.IsRvalueRef && !sourceEnum.empty()
                    && !at.IsScopedEnum)
                    to = referentType;
                else if (param.IsRvalueRef && !referentType.empty())
                {
                    const std::string sourceType = argumentIdentity(arg);
                    if ((!sourceType.empty() && sourceType != referentType
                            && ClassifyScalarArgConversion(arg, scalarReferent) == ScalarArgConversion::Widen)
                        || (!sourceEnum.empty() && !at.IsScopedEnum))
                        to = referentType;
                }
            }
            // An unscoped enum promotes to its promotion type; every other arithmetic target is a
            // conversion. A fixed underlying type narrower than int is a better promotion (4.2),
            // ranked 0 here since no other candidate can match an enum argument exactly.
            if (auto promoted = enumPromotedTypes_.find(sourceEnum);
                !at.Pointer && !sourceEnum.empty() && !at.IsScopedEnum && !to.empty()
                && promoted != enumPromotedTypes_.end())
            {
                if (reference && !constReference && !param.IsRvalueRef)
                {
                    out.rank = kCxxNonViableRank;
                    out.cxxViable = false;
                    out.from = at.TypeName;
                    continue;
                }
                const std::string promotedName = arithmeticName(promoted->second);
                const auto backing = enumBackingTypes.find(sourceEnum);
                const std::string backingName = backing != enumBackingTypes.end()
                    ? arithmeticName(backing->second) : std::string();
                // bool is narrower than int too: clang ranks `enum : bool` to bool over int.
                const bool narrowFixed = !backingName.empty()
                    && (backingName == "bool" || (integerBits(backingName) > 0
                                                  && integerBits(backingName) < 32));
                out.rank = narrowFixed && to == backingName ? 0
                    : !promotedName.empty() && to == promotedName ? 1 : 2;
                out.cxxViable = true;
                out.from = sourceEnum;
                if (reference)
                {
                    out.cvBase = to;
                    out.refTarget = to;
                    out.refBind = param.IsRvalueRef ? 1 : constReference ? 2 : 0;
                }
                continue;
            }
            if (reference && !constReference && !param.IsRvalueRef)
            {
                /*
                 * CXXCALL6: a non-const scalar `T&` binds a mutable lvalue of T itself directly
                 * ([dcl.init.ref] 5.1.1): an identity binding, exact like a by-value T (clang ties
                 * `f(double)` / `f(double&)`). A const T lvalue cannot bind ([dcl.init.ref] 5.3).
                 */
                const std::string referentType = arithmeticName(scalarReferent.TypeName);
                const std::string from = argumentIdentity(arg);
                // Only a declared reference: a deduction wrapper's `T&` was spelled for this very
                // argument (a `U&&` deduced from a const lvalue is `const T&` in C++).
                if (candidate.IsCxx && !candidate.UniqueName.starts_with("__cflat_tpl_") && referenceCvKnown
                    && sourceEnum.empty() && !referentType.empty() && from == referentType
                    && IsProvenCxxScalarLvalue(arg))
                {
                    const bool constSource = IsCxxConstScalarSource(arg);
                    out.rank = constSource ? kCxxNonViableRank : 0;
                    out.cxxViable = !constSource;
                    out.from = from;
                    out.cvBase = referentType;
                    out.cv = referenceCv;
                    out.refTarget = referentType;
                    out.refBind = 0;
                    out.scalarLvalueIdentity = true;
                }
                continue;
            }
            // Pointer -> integer is not a standard conversion (ruling: an explicit cast is needed), so
            // a pointer or function value is non-viable at a non-bool arithmetic parameter.
            if (candidate.IsCxx && !to.empty() && to != "bool" && !at.IsAlias && !at.IsRvalueRef
                && (at.Pointer || at.IsFunctionPointer || llvm::isa_and_nonnull<llvm::Function>(arg.Primary)))
            {
                out.rank = kCxxNonViableRank;
                out.cxxViable = false;
                out.from = at.TypeName.empty() ? arg.InferSourceTypeName : at.TypeName;
                continue;
            }
            const std::string from = argumentIdentity(arg);
            if (from.empty() || to.empty())
                continue;
            out.rank = arithmeticRank(from, to);
            out.cxxViable = true;
            out.from = from;
            if (reference)
            {
                out.cvBase = to;
                out.cv = referenceCv;
                out.refTarget = to;
                out.refBind = param.IsRvalueRef ? 1 : constReference ? 2 : 0;
            }
            out.constRefTemporary = out.rank > 0 && CxxConstScalarBindsTemporary(candidate, i, param, arg);
        }
        return ranks;
}

int LLVMBackend::CompareCxxConversionRanks(const std::vector<CxxConversionRank>& a,
                                           const std::vector<CxxConversionRank>& b, bool& crossing) const
{
        crossing = false;
        if (a.size() != b.size())
            return 2;
        // [over.ics.rank] tie-breakers between two sequences of the same rank.
        auto tieBreak = [&](const CxxConversionRank& x, const CxxConversionRank& y) {
            // RULING: at the same rank a materialized `const T&` scalar temporary loses to a by-value bind.
            if (x.constRefTemporary != y.constRefTemporary)
                return x.constRefTemporary ? 1 : -1;
            // 3.2.3: a derived-to-base `Base&&` bound to an rvalue beats `Base&` / `const Base&`.
            if (x.derivedRefBind != 0 && y.derivedRefBind != 0 && x.from == y.from
                && x.toClass == y.toClass && x.derivedRefBind != y.derivedRefBind)
                return x.derivedRefBind - y.derivedRefBind;
            // 3.2.5 / 3.2.6: from one source to one target, the less cv-qualified is better.
            if (!x.cvBase.empty() && x.cvBase == y.cvBase && x.from == y.from)
            {
                if (x.arrayReferenceCv >= 0 && y.arrayReferenceCv >= 0
                    && x.arrayReferenceCv != y.arrayReferenceCv)
                {
                    if ((x.arrayReferenceCv & y.arrayReferenceCv) == x.arrayReferenceCv) return -1;
                    if ((x.arrayReferenceCv & y.arrayReferenceCv) == y.arrayReferenceCv) return 1;
                }
                // Pointer-reference keys (PointerRefCvKey): the referent const decides only
                // between two references, so a reference and a by-value bind tie on pointee cv.
                const bool bothRefs = (x.cv & kCvPointerRef) != 0 && (y.cv & kCvPointerRef) != 0;
                const int xKey = x.cv & ~(bothRefs ? kCvPointerRef : kCvPointerRef | kCvReferentConst);
                const int yKey = y.cv & ~(bothRefs ? kCvPointerRef : kCvPointerRef | kCvReferentConst);
                if (xKey != yKey)
                {
                    if ((xKey & yKey) == xKey) return -1;
                    if ((xKey & yKey) == yKey) return 1;
                    return 0;
                }
                if (!x.refTarget.empty() && x.refTarget == y.refTarget && x.from == y.from
                    && x.refBind != 0 && y.refBind != 0)
                    return x.refBind - y.refBind;
            }
            // 4.4: from one class, to a more derived base is better, and any base beats void*.
            if (x.toClass.empty() || y.toClass.empty() || x.from != y.from || x.toClass == y.toClass)
                return 0;
            if (x.toClass == "void") return 1;
            if (y.toClass == "void") return -1;
            if (IsCxxBaseOf(y.toClass, x.toClass)
                || CollectCxxBaseRoutes(x.toClass, y.toClass, false).viaVirtual) return -1;
            if (IsCxxBaseOf(x.toClass, y.toClass)
                || CollectCxxBaseRoutes(y.toClass, x.toClass, false).viaVirtual) return 1;
            return 0;
        };
        bool aBetter = false;
        bool bBetter = false;
        for (size_t i = 0; i < a.size(); ++i)
        {
            const CxxConversionRank& x = a[i];
            const CxxConversionRank& y = b[i];
            int order = 0;
            // A known non-viable binding loses, including a cv-incompatible implicit object.
            const bool xNonViable = x.rank == kCxxNonViableRank || x.implicitObjectCvNonViable;
            const bool yNonViable = y.rank == kCxxNonViableRank || y.implicitObjectCvNonViable;
            if (xNonViable || yNonViable)
                order = xNonViable == yNonViable ? 0 : (xNonViable ? 1 : -1);
            else if ((x.rank == -2) != (y.rank == -2)
                && !(x.rank == -2 ? x : y).toClass.empty())
            {
                // Inherited member object (derived-to-base): an exact binding to the receiver wins,
                // a reference (cvBase) or by-value (empty cvBase; the free's object is the receiver).
                const CxxConversionRank& object = x.rank == -2 ? x : y;
                const CxxConversionRank& reference = x.rank == -2 ? y : x;
                if (reference.rank == 0 && (reference.cvBase == object.from || reference.cvBase.empty()))
                    order = x.rank == -2 ? 1 : -1;
                else if (reference.rank == 2 && !reference.toClass.empty() && object.from == reference.from)
                {
                    order = tieBreak(object, reference);
                    if (order == 0)
                    {
                        // A by-value or rvalue-reference base has no cv to compare: equal distance ties.
                        if (reference.cvBase.empty() || object.toClass != reference.toClass
                            || reference.cvBase != object.toClass)
                            return 2;
                        if ((object.second & reference.cv) == object.second)
                            order = object.second == reference.cv ? 0 : -1;
                        else if ((object.second & reference.cv) == reference.cv)
                            order = 1;
                    }
                    if (x.rank != -2) order = -order;
                }
                else
                    return 2;
            }
            else if (x.rank == -2 || y.rank == -2)
            {
                if (x.rank == -2 && y.rank == -2)
                {
                    if (x.from != y.from || x.objectIsRvalue != y.objectIsRvalue) return 2;
                    if (x.objectRef != y.objectRef
                        && x.objectRef != cflat_cinterop::CxxRefQualifierNone
                        && y.objectRef != cflat_cinterop::CxxRefQualifierNone)
                    {
                        const int preferred = x.objectIsRvalue
                            ? cflat_cinterop::CxxRefQualifierRValue
                            : cflat_cinterop::CxxRefQualifierLValue;
                        order = x.objectRef == preferred ? -1 : 1;
                    }
                    else if (x.second == y.second) order = 0;
                    else if ((x.second & y.second) == x.second) order = -1;
                    else if ((x.second & y.second) == y.second) order = 1;
                }
                else
                {
                    const CxxConversionRank& object = x.rank == -2 ? x : y;
                    const CxxConversionRank& reference = x.rank == -2 ? y : x;
                    if (object.toClass.empty() && reference.rank == 2
                        && !reference.toClass.empty() && object.from == reference.from)
                        order = -1;
                    else
                    {
                        if (reference.rank != 0 || reference.cvBase != object.from) return 2;
                        if (object.second == reference.cv) order = 0;
                        else if ((object.second & reference.cv) == object.second) order = -1;
                        else if ((object.second & reference.cv) == reference.cv) order = 1;
                    }
                    if (object.objectIsRvalue
                        && object.objectRef == cflat_cinterop::CxxRefQualifierRValue
                        && reference.refBind == 2)
                        order = -1;
                    if (x.rank != -2) order = -order;
                }
            }
            else if (x.rank < 0 || y.rank < 0)
                return 2;
            // An ellipsis conversion is worse than every other sequence; two are equal.
            else if (x.rank == kCxxEllipsisRank || y.rank == kCxxEllipsisRank)
                order = x.rank - y.rank;
            else if (x.rank < 3 || y.rank < 3)
                order = x.rank != y.rank ? x.rank - y.rank
                    : (x.boolConversion != y.boolConversion ? (x.boolConversion ? 1 : -1)
                                                           : tieBreak(x, y));
            // Two sequences through the SAME conversion function rank by the second standard
            // conversion; different functions (or an ambiguous one) are indistinguishable.
            // [over.ics.rank] 3.3 then 3.2: an rvalue reference binding the result wins (3.2.3),
            // then the less cv-qualified reference to the same class (3.2.6).
            else if (!x.userFunction.empty() && x.userFunction == y.userFunction)
            {
                if (x.second != y.second) order = x.second - y.second;
                else if (x.refBind != 0 && y.refBind != 0 && x.refBind != y.refBind)
                    order = x.refBind - y.refBind;
                else if (!x.refTarget.empty() && x.refTarget == y.refTarget && x.cv != y.cv
                         && x.cvBase == y.cvBase && !x.cvBase.empty())
                    order = (x.cv & y.cv) == x.cv ? -1 : (x.cv & y.cv) == y.cv ? 1 : 0;
            }
            // One converting constructor to one class: only the reference binding differs.
            else if (x.userFunction.empty() && y.userFunction.empty() && !x.refTarget.empty()
                     && x.refTarget == y.refTarget && x.from == y.from && x.refBind != 0
                     && y.refBind != 0)
                order = x.refBind - y.refBind;
            aBetter |= order < 0;
            bBetter |= order > 0;
        }
        crossing = aBetter && bBetter;
        if (aBetter == bBetter)
            return 0;
        return aBetter ? -1 : 1;
}

std::pair<std::vector<LLVMBackend::NamedVariable>, LLVMBackend::FunctionSymbol> LLVMBackend::ComputeOverloadFunction(
        const std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>>& candidates,
        std::vector<FunctionSymbol>* tiedOut, CxxPreferredOverload* preferredOut,
        bool* selectedPerfectOut, bool reportNullPointerTemplateAmbiguity,
        bool rankEnumToIntegerAsConversion)
{
        if (selectedPerfectOut != nullptr) *selectedPerfectOut = false;
        if (!candidates.empty() && candidates.front().first.size() == 1)
        {
            const NamedVariable& source = candidates.front().first.front();
            if (source.IsNormalizedCxxXvalue && !source.TypeAndValue.Pointer
                && IsCxxRecord(source.TypeAndValue.TypeName))
            {
                const std::string sourceType = source.TypeAndValue.TypeName;
                bool classPointer = false;
                bool voidPointer = false;
                std::string sourceName;
                for (const auto& [args, candidate] : candidates)
                {
                    if (!candidate.IsCxx || candidate.IsMethod || args.size() != 1
                        || candidate.Parameters.size() != 1 || !candidate.Parameters[0].Pointer
                        || candidate.Parameters[0].IsAlias || candidate.Parameters[0].IsRvalueRef)
                        continue;
                    if (candidate.Parameters[0].TypeName == sourceType) classPointer = true;
                    if (candidate.Parameters[0].TypeName == "void") voidPointer = true;
                    if (sourceName.empty()) sourceName = candidate.SourceName;
                }
                auto owner = cxxTypeOwnerGroup_.find(sourceType);
                if (classPointer && voidPointer && !sourceName.empty()
                    && owner != cxxTypeOwnerGroup_.end())
                {
                    std::string sourceSpelling;
                    if (CxxSpellingForCflatType(sourceType, sourceSpelling))
                    {
                        CxxRequestGroup group = MakeCxxClassRequestGroup(owner->second, sourceType);
                        if (!group.headers.empty())
                        {
                            for (size_t pos = 0; (pos = sourceName.find('.', pos)) != std::string::npos;
                                 pos += 2)
                                sourceName.replace(pos, 1, "::");
                            const std::string wrapperName = std::format(
                                "__cflat_xvptr_overload_{:016x}",
                                std::hash<std::string>{}(sourceType + "|" + sourceName));
                            const std::string wrapperSource = "extern \"C\" __attribute__((weak)) void "
                                + wrapperName + "(" + sourceSpelling + " * p0) { (void)"
                                + sourceName + "(static_cast<" + sourceSpelling
                                + " &&>(*p0)); }\n";
                            CxxRequestGroupScope groupScope(*this, &group);
                            CSigEntry signature;
                            std::string error;
                            if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                    "XVALUE_POINTER_OVERLOAD", signature, error)
                                && error.find("ambiguous") != std::string::npos)
                            {
                                if (const size_t newline = error.find('\n'); newline != std::string::npos)
                                    error.resize(newline);
                                LogError("clang: " + error);
                            }
                        }
                    }
                }
            }
        }
        // One viable candidate and the facts the tie-breaks below read.
        struct Ranked
        {
            const std::pair<std::vector<NamedVariable>, FunctionSymbol>* pair = nullptr;
            bool perfectMatch = false;
            bool enumToIntegerConversion = false;
            // Function-pointer arguments whose indirection shape disagrees with the parameter.
            int shapeMismatches = 0;
            // Integer -> bool coercions. Without it `sb.append(n)` picked append(bool) over
            // append(int) purely by declaration order.
            int boolCoercions = 0;
            // Parameters left to their defaults. An exact-arity overload (the C++ default
            // wrapper `f(a)` next to `f(a, b = expr)`) beats one that would fill defaults in.
            int omitted = 0;
            // Arguments bound through the `iterator -> const_iterator` conversion. Fewer wins, so
            // an overload declared over the argument's own specialization is never displaced.
            int constAddedConversions = 0;
            // Pointer arguments whose value category prefers the OTHER of a `T*&` / `T*const&`
            // overload pair. Fewer wins, so the binding C++ picks is taken.
            int refPtrConstMismatches = 0;
            // Aggregate fallback for user-defined conversions; full C++ sets use per-argument ranks.
            // The extra cost/name fields describe conversion operators when this fallback is used.
            int userConversions = 0;
            int userConversionCost = 0;
            std::string userConversionNames;
            int moveScore = 0;
            // Arguments bound by materializing a temporary for a C++ `const T&` scalar parameter.
            // A materialization is strictly worse than a by-value or rvalue-ref bind (ruling).
            int constRefMaterializations = 0;
            // Prefer matching C++ record-pointer pointee constness (adding const ranks worse).
            int cxxPointeeConstMismatches = 0;
            // Callback parameters whose pointee const disagrees with the argument's; read only
            // between candidates identical up to that const (preferCallbackConstSpelling).
            int callbackConstMismatches = 0;
            // An argument reaching a C++ callback parameter whose signature is not available.
            // preferCallbackConstSpelling declines in that case.
            bool callbackConstUnproven = false;
            // Not viable in C++ (dropped pointee const); removed while any other candidate is
            // viable, else kept so the selected-candidate guard refuses it.
            bool cxxPointeeConstNotViable = false;
            // A callback parameter whose signature C++ cannot convert; set with cxxPointeeConstNotViable.
            // Kept only when nothing else is viable, and then refused instead of picked.
            bool cxxCallbackNotViable = false;
            // Native: a floating pointee against an unrelated primitive pointee (int* into double*).
            // Removed while any other candidate is viable, else kept (legacy accept, master pick).
            bool unrelatedPointeeNotViable = false;
            // Native: the parameter discards the argument's pointee const (#6).
            bool constDiscardNotViable = false;
            // A normalized C++ class xvalue cannot bind a same-class pointer value parameter.
            bool normalizedCxxXvaluePointerNotViable = false;
            bool defaultArgumentNotViable = false;
            // In a C++ overload set containing the same T& and const T& parameter, an
            // lvalue binds to T&. Count only this exact sibling comparison.
            int mutableRefPreference = 0;
            // Per argument: RankIntegerConversion cost, or -1 where no integer identity judged it.
            std::vector<int> integerCosts;
            // Per argument: standard conversion cost, including a literal zero to a pointer.
            std::vector<int> standardCosts;
            // Per argument: native pointer conversion cost, or -1 when pointer rank is unjudged.
            std::vector<int> pointerCosts;
            // Native arguments past the declared list receive ellipsis conversion sequences.
            std::vector<bool> ellipsisArguments;
            // Declared arguments converted through a user conversion or bool coercion.
            std::vector<bool> userConversionArguments;
            std::vector<bool> boolCoercionArguments;
            int nullPointerConversions = 0;
        };
        std::vector<Ranked> perfect;
        std::vector<Ranked> possible;   // the promotion/implicit tier
        const std::pair<std::vector<NamedVariable>, FunctionSymbol>* variadicFallback = nullptr;
        // A variadic candidate that drops a record pointee const: C++ keeps it only when
        // nothing else is viable, so it never displaces the tiers (see cxxPointeeConstNotViable).
        const std::pair<std::vector<NamedVariable>, FunctionSymbol>* variadicConstDropFallback = nullptr;
        // C++ variadics whose ellipsis receives an argument: ranked pairwise with the C++ set below.
        std::vector<const std::pair<std::vector<NamedVariable>, FunctionSymbol>*> cxxEllipsisCandidates;
        auto isStringLiteralValue = [&](llvm::Value* value) {
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(
                value == nullptr ? nullptr : value->stripPointerCasts());
            return constant != nullptr && IsStringLiteralConstant(constant);
        };
        auto stringLiteralFitsArrayReference = [&](const FunctionSymbol& candidate, size_t index,
                                                   const NamedVariable& arg) {
            if (!candidate.IsCxx || !CxxArrayReferenceSpelling(candidate, index)
                || (!arg.IsStringLiteral && !isStringLiteralValue(arg.Primary)))
                return true;
            const auto extent = FixedCxxArrayReferenceExtent(
                CxxReferenceParameterSpelling(candidate, index));
            auto* literal = llvm::dyn_cast_or_null<llvm::Constant>(
                arg.Primary == nullptr ? nullptr : arg.Primary->stripPointerCasts());
            const auto length = stringLiteralLenByPtr.find(literal);
            return !extent || length == stringLiteralLenByPtr.end() || length->second < 0
                || *extent == static_cast<uint64_t>(length->second) + 1;
        };
        // Cost of one const-added binding, weighted so a value/reference pair does not tie into
        // declaration order: same polarity as the equal-spelling arm (reference wins an lvalue).
        auto constAddedBindingCost = [&](const NamedVariable& arg, const TypeAndValue& param,
                                         bool cxx) {
            const bool rvalue = cxx ? IsCxxRvalueReferenceArgument(arg)
                                    : IsRvalueReferenceArgument(arg);
            const bool preferred = param.IsAlias
                ? !rvalue : rvalue;
            return preferred ? 1 : 2;
        };
        auto receiverRefQualifierMatches = [&](const FunctionSymbol& candidate,
                                                const std::vector<NamedVariable>& arguments) {
            // CVTIE r2: a wrapper bound for one value category and constness never serves another.
            if (candidate.UniqueName.starts_with("__cflat_udc_"))
                for (size_t i = 0; i < arguments.size() && i < candidate.Parameters.size(); ++i)
                {
                    const TypeAndValue& slot = candidate.Parameters[i];
                    if (slot.VariableName == "this" || !(slot.IsAlias || slot.IsRvalueRef)
                        || !IsCxxRecord(slot.TypeName))
                        continue;
                    const TypeAndValue& given = arguments[i].TypeAndValue;
                    if (slot.IsRvalueRef != IsCxxRvalueReferenceArgument(arguments[i])
                        || slot.CxxConstRef() != (given.IsConstObject() || given.CxxConstRef()))
                        return false;
                }
            // An implicit-conversion member wrapper (p0 named "this") binds its receiver too.
            const bool memberWrapper = !candidate.Parameters.empty()
                && candidate.UniqueName.starts_with("__cflat_udc_")
                && candidate.Parameters.front().VariableName == "this";
            if (!candidate.IsCxx || !(candidate.IsMethod || memberWrapper)
                || candidate.CxxRefQualifier == cflat_cinterop::CxxRefQualifierNone
                || candidate.Parameters.empty() || arguments.empty())
                return true;
            return CxxImplicitObjectRefBinds(IsCxxObjectRvalue(arguments.front()), candidate);
        };

        /*
         * C++ converts a pointer to bool by a standard conversion, which beats any converting
         * constructor. Verify that a bool sibling is viable across all arguments before suppressing
         * the class conversion candidate, then let ordinary C++ ranking select the bool overload.
         */
        auto pointerShadowedByBool = [&](const NamedVariable& arg, size_t index) {
            if (!arg.TypeAndValue.Pointer || !arg.TypeAndValue.TypeName.empty()) return false;
            for (const auto& [otherArgs, other] : candidates)
            {
                if (index >= other.Parameters.size() || index >= otherArgs.size()
                    || !IsCxxBoolSiblingParameter(other.Parameters[index]))
                    continue;
                std::vector<NamedVariable> probeArgs = otherArgs;
                NamedVariable asBool;
                asBool.Primary = llvm::ConstantInt::getTrue(*context);
                asBool.BaseType = asBool.Primary->getType();
                asBool.InferSourceTypeName = "bool";
                asBool.IsRvalue = true;
                probeArgs[index] = std::move(asBool);
                const std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> one = {
                    { std::move(probeArgs), other } };
                if (!ComputeOverloadFunction(one).second.Parameters.empty()) return true;
            }
            return false;
        };
        auto tupleConversionCost = [&](const NamedVariable& argument,
                                       const TypeAndValue& parameter,
                                       bool cxx) -> std::optional<int> {
            return TupleLiteralElementCost(argument, parameter, cxx);
        };

        bool hasNamedArguments = false;
        for (const auto& pair : candidates)
        {
            const auto& [arguments, candidate] = pair;

            // Ref-qualified C++ members constrain the value category of the implicit receiver,
            // independently of the argument categories scored below.
            if (!receiverRefQualifierMatches(candidate, arguments)) continue;
            // Reference cv viability is per candidate, before any tier: a `T&&` refusing a const
            // object must never empty a tier its `const T&&` sibling would have filled.
            if (CxxCandidateReferenceDropsCv(arguments, candidate)) continue;

            if (candidate.Variadic)
            {
                // Code values in an ellipsis tail have no declared parameter to reject them.
                // Declared parameters use normal scoring; only the untyped tail skips it.
                bool declaredParamRefuses = false;
                bool variadicDropsPointeeConst = false;
                auto varParamItr = candidate.Parameters.begin();
                for (const auto& arg : arguments)
                {
                    if (varParamItr == candidate.Parameters.end()) break;
                    if (ArgumentIsCodeValue(arg, arg.CastOccurrenceId) && !ParameterAcceptsCodeValue(*varParamItr))
                        declaredParamRefuses = true;
                    // A DECLARED parameter of a variadic candidate is judged like any other:
                    // narrowing into it has no conversion and reached the module verifier.
                    if (const ScalarArgConversion conv = ClassifyScalarArgConversion(arg,
                            ScalarArgumentReferent(*varParamItr));
                        conv == ScalarArgConversion::Narrow || conv == ScalarArgConversion::EnumMismatch)
                        declaredParamRefuses = true;
                    // T85: C++ declared parameters refuse unrelated primitive pointees too.
                    if (IsUnrelatedPointeeArgument(arg, candidate,
                            (size_t)std::distance(candidate.Parameters.begin(), varParamItr)))
                        declaredParamRefuses = true;
                    if (candidate.IsCxx
                        && CxxCandidatePointeeConstRelation(candidate,
                               (size_t)std::distance(candidate.Parameters.begin(), varParamItr),
                               arg, *varParamItr)
                               == CxxPointeeConstRelation::Drops)
                        variadicDropsPointeeConst = true;
                    ++varParamItr;
                }
                if (declaredParamRefuses)
                    continue;
                // C++ [over.ics.ellipsis]: only an argument the ellipsis receives has the worst
                // conversion. With none, the candidate ranks on its declared parameters below.
                const bool ellipsisUnused = candidate.IsCxx
                    && arguments.size() <= candidate.Parameters.size();
                if (candidate.IsCxx && !ellipsisUnused)
                {
                    if (variadicDropsPointeeConst)
                    {
                        if (variadicConstDropFallback == nullptr) variadicConstDropFallback = &pair;
                        continue;
                    }
                    // Variadic is a fallback: prefer any exact non-variadic match over it. For a
                    // C++ set, an ellipsis candidate loses to every viable sibling.
                    variadicFallback = &pair;
                    cxxEllipsisCandidates.push_back(&pair);
                    continue;
                }
            }

            bool perfectMatch = true;
            bool promotionMatch = true;
            bool implicitMatch = true;
            // Function-pointer arguments whose indirection shape disagrees with the parameter.
            int shapeMismatches = 0;
            // Arguments bound to a 'bool' parameter through the integer -> bool coercion.
            int boolCoercions = 0;
            int constRefMaterializations = 0;
            int mutableRefPreference = 0;
            std::vector<int> standardCosts;
            int nullPointerConversions = 0;
            // Arguments bound through the `iterator -> const_iterator` conversion.
            int constAddedConversions = 0;
            int refPtrConstMismatches = 0;
            int cxxPointeeConstMismatches = 0;
            int callbackConstMismatches = 0;
            bool callbackConstUnproven = false;
            bool cxxPointeeConstNotViable = false;
            bool cxxCallbackNotViable = false;
            bool unrelatedPointeeNotViable = false;
            bool constDiscardNotViable = false;
            bool normalizedCxxXvaluePointerNotViable = false;
            // T142: a `default` argument binds only a by-value parameter.
            bool defaultArgumentNotViable = false;
            // Arguments bound through a user-defined conversion; the extra fields describe
            // conversion operators (see Ranked for the aggregate fallback).
            int userConversions = 0;
            int userConversionCost = 0;
            std::string userConversionNames;
            std::vector<int> integerCosts;
            std::vector<int> pointerCosts;
            std::vector<bool> userConversionArguments(arguments.size(), false);
            std::vector<bool> boolCoercionArguments(arguments.size(), false);
            bool enumToIntegerConversion = false;
            integerCosts.reserve(arguments.size());
            pointerCosts.reserve(arguments.size());
            std::optional<std::vector<CxxConversionRank>> enumArrayRanks;

            auto candidateParamItr = candidate.Parameters.begin();
            for (const auto& arg : arguments)
            {
                // MatchFunction retains explicit labels; positional local reads leave this empty.
                hasNamedArguments |= !arg.TypeAndValue.VariableName.empty();
                if (candidateParamItr == candidate.Parameters.end())
                {
                    if (candidate.Variadic) break;
                    perfectMatch = promotionMatch = implicitMatch = false;
                    break;
                }
                int result = -1;
                int tupleCost = -1;
                bool tuplePair = false;
                bool coreUniqueAddressToRawSlot = false;
                if (arg.IsDefaultArgument && candidateParamItr != candidate.Parameters.end()
                    && IsReferenceOrSinkParameter(*candidateParamItr))
                    defaultArgumentNotViable = true;
                if (candidateParamItr != candidate.Parameters.end()
                    && arg.IsNormalizedCxxXvalue
                    && !arg.TypeAndValue.Pointer
                    && IsCxxRecord(arg.TypeAndValue.TypeName)
                    && candidateParamItr->Pointer && !candidateParamItr->IsAlias
                    && !candidateParamItr->IsRvalueRef
                    && candidateParamItr->TypeName == arg.TypeAndValue.TypeName
                    && !HasImplicitClassPointerConversion(arg.TypeAndValue.TypeName,
                                                          candidateParamItr->TypeName,
                                                          candidateParamItr->PointeeConstBit()))
                    normalizedCxxXvaluePointerNotViable = true;
                if (candidate.IsCxx && candidateParamItr != candidate.Parameters.end())
                {
                    const auto relation = CxxCandidatePointeeConstRelation(candidate,
                        (size_t)std::distance(candidate.Parameters.begin(), candidateParamItr),
                        arg, *candidateParamItr);
                    if (relation == CxxPointeeConstRelation::Drops)
                        cxxPointeeConstMismatches += 2;
                    else if (relation == CxxPointeeConstRelation::Adds)
                        cxxPointeeConstMismatches += 1;
                    const size_t paramIndex = std::distance(
                        candidate.Parameters.begin(), candidateParamItr);
                    const bool invalidPointerRefBinding = candidate.IsCxx
                        && CxxPointerReferenceBindingInvalid(candidate, paramIndex, arg,
                                                             *candidateParamItr, relation);
                    // Also not viable: a dropped pointee const or an inner-const change at **.
                    const std::string paramSpelling = CxxReferenceParameterSpelling(candidate, paramIndex);
                    const uint32_t argSourceMask = arg.TypeAndValue.PointeeConstMask()
                        | (CxxArgumentPointeeConst(arg) ? 1u : 0u);
                    if (relation == CxxPointeeConstRelation::Drops
                        || (relation == CxxPointeeConstRelation::Adds
                            && arg.TypeAndValue.ElemPointer
                            && !IsCxxDeepQualificationConversion(arg.TypeAndValue, argSourceMask,
                                *candidateParamItr, paramSpelling))
                        || CxxDeepCvrAddRefused(arg.TypeAndValue, argSourceMask, *candidateParamItr, paramSpelling)
                        || invalidPointerRefBinding
                        || CxxDeepClassPointerArgInvalid(candidate, paramIndex, arg, *candidateParamItr))
                        cxxPointeeConstNotViable = true;
                }
                // C++ callback parameters: a function-pointer type has no implicit pointee-const or
                // return-const conversion, so a proven mismatch is not viable (clang refuses it).
                if (candidate.IsCxx && candidateParamItr != candidate.Parameters.end()
                    && candidateParamItr->IsFunctionPointer)
                {
                    // A named function's symbol or a function-pointer value's own signature.
                    // A value's variable carries its signature in FuncPtrParams (IsFunctionPointer
                    // may be unset on it); a named function's is re-derived from its symbol.
                    TypeAndValue argSig;
                    bool haveSig = false;
                    auto recoverValueSignature = [&](const TypeAndValue& type) {
                        if (!type.FuncPtrReturnTypeName.empty())
                        {
                            argSig = type;
                            return true;
                        }
                        if (const auto* encoded = GetEncodedClosureType(type.TypeName))
                        {
                            argSig = *encoded;
                            return true;
                        }
                        return false;
                    };
                    haveSig = arg.HasOriginalArgumentType
                        && recoverValueSignature(arg.OriginalArgumentType);
                    if (!haveSig) haveSig = recoverValueSignature(arg.TypeAndValue);
                    if (!haveSig && arg.TypeAndValue.TypeName.empty() && !arg.CallerName.empty())
                        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(arg.Primary))
                        {
                            argSig = FuncPtrSigOfBoundFunction(arg.CallerName, fn);
                            haveSig = argSig.IsFunctionPointer;
                        }
                    const auto& want = candidateParamItr->FuncPtrParams;
                    if (haveSig && argSig.FuncPtrParams.size() == want.size())
                    {
                        // A C++ reference parameter on either side is CFlat's pointer bridge (`int*`
                        // for `const int&`); its const stays master's result.
                        auto isRefParam = [](const TypeAndValue::FuncPtrParam& q)
                        { return q.IsCxxLvalueRef || q.IsAlias || q.IsCxxRefToPointer; };
                        for (size_t k = 0; k < want.size(); ++k)
                            if (argSig.FuncPtrParams[k].IsPointeeConst != want[k].IsPointeeConst)
                            {
                                callbackConstMismatches += 1;
                                if (!isRefParam(want[k]) && !isRefParam(argSig.FuncPtrParams[k]))
                                    cxxPointeeConstNotViable = cxxCallbackNotViable = true;
                            }
                        // Return pointee const, when both signatures recorded a pointer result.
                        if (argSig.FuncPtrReturnPointer && candidateParamItr->FuncPtrReturnPointer
                            && argSig.FuncPtrReturnConstMask >= 0
                            && candidateParamItr->FuncPtrReturnConstMask >= 0
                            && ((argSig.FuncPtrReturnConstMask ^ candidateParamItr->FuncPtrReturnConstMask) & 1))
                        {
                            callbackConstMismatches += 1;
                            cxxPointeeConstNotViable = cxxCallbackNotViable = true;
                        }
                    }
                    else
                        callbackConstUnproven = true;
                }
                // Set ONLY by the two `const T&` scalar arms below, so the integer-identity
                // ranking reads the REFERENT for candidates only those arms make viable.
                std::string constRefReferentIdentity;
                // True when one of those arms bound this argument, integer referent or not.
                bool constRefReferentArm = false;
                bool cxxUserCtorConversion = false;
                bool userConversionForArgument = false;
                // Neither direction converts: a scoped enum to anything but itself, nor an integer to
                // any C++ enum parameter (scoped or unscoped).
                const bool scopedEnumMismatch = candidate.IsCxx
                    && (((arg.TypeAndValue.IsScopedEnum
                            || IsScopedEnumTypeName(arg.TypeAndValue.TypeName))
                        && !IsScopedEnumMatch(arg.TypeAndValue, *candidateParamItr))
                        || CxxEnumParameterRefusesArgument(arg, arg.TypeAndValue, *candidateParamItr)
                        || CxxDistinctEnumArgument(arg, *candidateParamItr));

                // A C++ rvalue-reference parameter is address-passed like an alias, but an
                // lvalue cannot bind it. Keep the candidate visible for the move diagnostic.
                const bool argIsCxxRvalue = candidate.IsCxx
                    && IsCxxRvalueReferenceArgument(arg);
                const size_t paramIndex = std::distance(candidate.Parameters.begin(), candidateParamItr);
                const int userConversionsBeforeArgument = userConversions;
                const int boolCoercionsBeforeArgument = boolCoercions;
                const bool cxxPointerValueParam = candidate.IsCxx
                    && !candidateParamItr->IsAlias && !candidateParamItr->IsRvalueRef
                    && !candidateParamItr->IsCxxRefToPointer && !candidateParamItr->IsArrayView
                    && !CxxArrayReferenceSpelling(candidate, paramIndex)
                    && (candidateParamItr->Pointer || candidateParamItr->IsFunctionPointer);
                const bool cxxIntegerValue = !arg.TypeAndValue.Pointer && arg.BaseType != nullptr
                    && arg.BaseType->isIntegerTy();
                if (cxxPointerValueParam && cxxIntegerValue
                    && !IsNullPointerConstantArgument(arg, true))
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }
                if (candidate.IsCxx && candidateParamItr->CxxConstRef()
                    && !IsCxxRvalueReferenceArgument(arg))
                {
                    const bool hasMutableSibling = std::any_of(candidates.begin(), candidates.end(),
                        [&](const auto& sibling) {
                            const auto& symbol = sibling.second;
                            return symbol.IsCxx && symbol.SourceName == candidate.SourceName
                                && paramIndex < symbol.Parameters.size()
                                && symbol.Parameters.size() == candidate.Parameters.size()
                                && symbol.Parameters[paramIndex].TypeName == candidateParamItr->TypeName
                                && symbol.Parameters[paramIndex].IsAlias
                                && !symbol.Parameters[paramIndex].CxxConstRef()
                                && !symbol.Parameters[paramIndex].IsRvalueRef;
                        });
                    if (hasMutableSibling) ++mutableRefPreference;
                }
                const bool cxxIndirectValueParam = candidate.IsCxx
                    && candidate.CxxAbi.valid
                    && paramIndex < candidate.CxxAbi.params.size()
                    && candidate.CxxAbi.params[paramIndex].kind == cflat_cinterop::RawAbiSlot::Indirect;
                const std::string cxxParamSpelling =
                    CxxReferenceParameterSpelling(candidate, paramIndex);
                const bool cxxRvalueReference = candidateParamItr->IsRvalueRef
                    || cxxParamSpelling.find("&&") != std::string::npos;
                const bool cxxConstReference = candidateParamItr->CxxConstRef()
                    || cxxParamSpelling.rfind("const ", 0) == 0;
                // std::nullptr_t maps to void*, but only a null pointer constant converts to it
                // ([conv.ptr]): a non-null pointer never binds `reset(nullptr_t)`.
                if (candidate.IsCxx && CxxSpellingIsNullptrT(cxxParamSpelling)
                    && !IsNullptrLiteralArgument(arg) && !IsNullPointerConstantArgument(arg, candidate.IsCxx)
                    && !arg.TypeAndValue.IsCxxNullptrT)
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }
                // A deduction wrapper IS the specialization for the argument types it was made
                // for: `nullptr` after `int*` (or `void*` after `int*`) deduces another one in
                // C++, never converts into this one. No match, so the call requests its own.
                if (candidate.IsCxx && cxxDeductionWrappers_.count(candidate.UniqueName) != 0
                    && !(candidate.IsMethod && paramIndex == 0)
                    && CxxDeductionWrapperDeducesOther(arg, *candidateParamItr,
                                                       CxxSpellingIsNullptrT(cxxParamSpelling),
                                                       candidate, paramIndex))
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }
                // An lvalue of an UNRELATED type binds `X&&` through the temporary a non-explicit
                // converting constructor of X makes ([dcl.init.ref]); the temporary is the rvalue.
                if (candidateParamItr->IsRvalueRef
                    && !(candidate.IsCxx ? argIsCxxRvalue : IsRvalueReferenceArgument(arg))
                    && !(candidate.IsCxx && !(candidate.IsMethod && paramIndex == 0)
                         && IsCxxConvertingTemporaryForRvalueRef(arg, *candidateParamItr,
                                                              candidates.size() > 1)))
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }

                if (candidate.IsCxx && argIsCxxRvalue
                    && candidateParamItr->IsAlias && !candidateParamItr->IsRvalueRef
                    && !candidateParamItr->CxxConstRef()
                    && !(cxxIndirectValueParam && !cxxConstReference && !cxxRvalueReference)
                    && !cxxRvalueReference
                    && !cxxConstReference
                    && !(arg.CxxLvalueKind == 0 && IsCxxAddressOfObjectArgument(arg))
                    && IsCxxReferenceParameter(candidate, paramIndex)
                    && (!arg.BaseType || !arg.BaseType->isStructTy()
                        || candidateParamItr->TypeName == arg.TypeAndValue.TypeName
                        || (arg.TypeAndValue.TypeName == "std.string"
                            && (candidateParamItr->TypeName == "string"
                                || candidateParamItr->TypeName == "void")))
                    && CxxReferenceArgumentMatches(*candidateParamItr, arg))
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }

                // A value of the null type: [conv.bool] converts it to bool only by direct-
                // initialization, never at a call; at a std::nullptr_t parameter it is identity.
                const bool cxxNullArgument = candidate.IsCxx && IsCxxNullTypedArgument(arg);
                if (cxxNullArgument && !candidateParamItr->Pointer && !candidateParamItr->IsAlias
                    && candidateParamItr->TypeName == "bool")
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }
                if (cxxNullArgument && CxxNullCannotBindClassReference(candidate, *candidateParamItr, arg))
                {
                    perfectMatch = false;
                    promotionMatch = false;
                    implicitMatch = false;
                    break;
                }
                if (cxxNullArgument && !candidateParamItr->IsFunctionPointer
                    && (candidateParamItr->IsCxxNullptrT || CxxSpellingIsNullptrT(cxxParamSpelling)))
                {
                    result = 0;
                }
                // function<T> parameter: accept any function-compatible argument (named function,
                // lambda fat struct, or stored function<T> variable). Type fidelity is checked at codegen.
                // An encoded closure param (list<Lambda<...>>::add's `T value`, gap a) accepts the same
                // arguments; an encoded closure arg satisfies a function<T> param likewise.
                else if (candidate.IsCxx && candidateParamItr->IsFunctionPointer
                    && IsNullPointerConstantArgument(arg, candidate.IsCxx))
                {
                    result = 1;
                    ++nullPointerConversions;
                }
                else if ((candidateParamItr->IsFunctionPointer || IsEncodedClosureType(candidateParamItr->TypeName))
                    && (ArgumentIsFunctionPointerish(arg)
                        || (arg.BaseType && arg.BaseType->isPointerTy())))
                {
                    // `function<T>`, `function<T>*` and `function<T>[]` are three DISTINCT
                    // overloads. A C++ reference to function<T> binds the value's slot, so rank
                    // its referent as the value shape rather than as a function<T>* parameter.
                    const bool functionPointerReference = candidate.IsCxx
                        && candidateParamItr->IsFunctionPointer
                        && (candidateParamItr->IsAlias || candidateParamItr->IsRvalueRef);
                    const int paramShape = functionPointerReference ? 0
                        : FunctionPointerShapeOf(*candidateParamItr, nullptr);
                    result = FunctionPointerShapeOf(arg.TypeAndValue, &arg) == paramShape ? 0 : 1;
                    if (result != 0)
                        shapeMismatches++;

                    // Shapes agree: signatures that provably name different function types are
                    // proof. Only at equal shape - a shape mismatch stays score-1 bindable.
                    const TypeAndValue& functionPointerArgument = arg.HasOriginalArgumentType
                        ? arg.OriginalArgumentType : arg.TypeAndValue;
                    // 'FN[]' and 'FN*[]' share a shape; each overload takes only its own element star.
                    // A lone candidate lets the call-site element gate state the reason.
                    if (result == 0 && candidates.size() > 1
                        && FunctionPointerViewElementPointerMismatch(functionPointerArgument, *candidateParamItr))
                        result = -1;
                    bool callbackSignatureDiffers = false;
                    bool callbackConstDiffers = false;
                    if (result == 0)
                    {
                        std::string callbackConstFrom, callbackConstTo;
                        callbackSignatureDiffers =
                            FuncPtrSignaturesProvablyDiffer(llvm::isa_and_nonnull<llvm::Function>(arg.Primary)
                                ? AliasAlignedCallbackSig(functionPointerArgument, *candidateParamItr) : functionPointerArgument,
                                *candidateParamItr);
                        // A pointee-const-only difference ranks below an exact twin but stays
                        // bindable, so a lone candidate still reports the discarded const.
                        callbackConstDiffers = !callbackSignatureDiffers
                            && FuncPtrPointeeConstDiffers(functionPointerArgument, *candidateParamItr,
                                callbackConstFrom, callbackConstTo);
                    }
                    if (callbackSignatureDiffers)
                    {
                        if (FuncPtrFewerParamsCanAdapt(functionPointerArgument, *candidateParamItr)
                            && ClosureValueCanAdaptToSlot(arg, *candidateParamItr))
                            result = 1;
                        else
                            result = -1;
                    }
                    else if (callbackConstDiffers)
                        result = 1;
                    // A NAMED function argument carries its signature in the function table, not
                    // on the argument, so it needs the overload-set form of the same proof.
                    if (result != -1 && NamedFunctionArgMismatches(arg, *candidateParamItr))
                        result = -1;
                }
                else if (arg.TypeAndValue.TypeName != "")
                {
                    // Resolve enum types for comparison: if either arg or param is an enum, use its backing type
                    auto resolveName = [&](const std::string& tn) -> std::string
                        {
                            if (tn.empty()) return tn;
                            if (IsScopedEnumTypeName(tn)) return tn;
                            auto it = enumBackingTypes.find(tn);
                            return (it != enumBackingTypes.end()) ? it->second : tn;
                        };

                    LLVMBackend::TypeAndValue tmpArg = arg.TypeAndValue;
                    LLVMBackend::TypeAndValue tmpParam = *candidateParamItr;
                    const size_t paramIndex = std::distance(candidate.Parameters.begin(), candidateParamItr);

                    CxxPointerReferenceInfo tmpParamPointerRef;
                    if (candidate.IsCxx && arg.TypeAndValue.Pointer
                        && !(candidate.IsMethod && paramIndex == 0))
                        tmpParamPointerRef = CxxPointerReferenceProperties(
                            candidate, paramIndex, *candidateParamItr);

                    tmpArg.TypeName = resolveName(tmpArg.TypeName);
                    tmpParam.TypeName = resolveName(tmpParam.TypeName);

                    bool coreUniqueValueReceiver = !tmpArg.Pointer && tmpParam.Pointer
                        && tmpArg.TypeName == tmpParam.TypeName;
                    // A raw owning pointer binds by constructing the core value at the call site.
                    // The constructor is the ownership boundary and rejects borrowed pointers.
                    bool rawPointerToCoreUnique = IsRawPointerToCoreUnique(arg, tmpParam);
                    // A blessed core unique value is implicitly convertible to its raw pointee.
                    bool coreUniqueToRawPointer = !tmpArg.Pointer
                        && IsCoreUniqueToRawPointer(arg, tmpParam);
                    // A `unique<X>*` OUT-parameter accepts a pointer to X: the wrapper is a
                    // single-slot value of the same layout, so the callee's copy-out lands in
                    // the caller's slot as the borrow the builtin spelling handed back.
                    bool coreUniqueOutParam = tmpParam.Pointer && !tmpParam.ElemPointer
                        && tmpArg.Pointer && IsCoreUniqueType(tmpParam.TypeName)
                        && MangledGenericArgument(*this, tmpParam.TypeName) == tmpArg.TypeName;
                    // Preserve legacy CFlat calls that used `&owner` as `T**`; an exact
                    // `unique<T>*` overload still outranks this slot-address compatibility.
                    coreUniqueAddressToRawSlot = IsAddressedUniqueSlotToRawSlot(arg, tmpArg, tmpParam);
                    const bool cxxByValueParam = candidate.IsCxx
                        && ((paramIndex < candidate.Recipe.paramSlots.size()
                             && candidate.Recipe.paramSlots[paramIndex].kind == AbiSlot::ByVal)
                            || (candidates.size() > 1
                                && [&] {
                                    const size_t sourceTemplate = arg.TypeAndValue.TypeName.find('$');
                                    const size_t targetTemplate = candidateParamItr->TypeName.find('$');
                                    return sourceTemplate != std::string::npos
                                        && targetTemplate != std::string::npos
                                        && !candidateParamItr->Pointer && !candidateParamItr->IsAlias
                                        && !candidateParamItr->IsRvalueRef
                                        && IsCxxRecord(candidateParamItr->TypeName);
                                }()));
                    const bool cxxIndirectValueParam = candidate.IsCxx
                        && candidate.CxxAbi.valid
                        && paramIndex < candidate.CxxAbi.params.size()
                        && candidate.CxxAbi.params[paramIndex].kind == cflat_cinterop::RawAbiSlot::Indirect;
                    // C++ never applies a USER-DEFINED conversion to the implicit object
                    // argument of a member call ([over.match.funcs]): `x.slice(0)` must not
                    // convert x into some other class that happens to have a `slice` member.
                    const bool cxxReceiverParam = candidate.IsCxx && candidate.IsMethod
                                               && paramIndex == 0;
                    cxxUserCtorConversion = !cxxReceiverParam
                        && !pointerShadowedByBool(arg, paramIndex)
                        && (CanImplicitlyConstructCxxClass(arg, *candidateParamItr,
                                cxxByValueParam || cxxIndirectValueParam, candidates.size() > 1)
                            || (!candidate.IsCxx
                                && CflatClassParamCopyInitsByCtorTemplate(arg, *candidateParamItr))
                            || (nativeConvertingCtorArgs_ && !candidate.IsCxx
                                && NativeConvertingCtorArgument(arg, *candidateParamItr)));
                    if (cxxUserCtorConversion)
                    {
                        result = 1;
                        if (candidate.IsCxx)
                        {
                            ++userConversions;
                            userConversionForArgument = true;
                        }
                        else
                        {
                            // A CFlat callee's converting ctor is a user conversion too: two through
                            // different classes tie (ambiguous), a standard sequence beats it.
                            ++userConversions;
                            userConversionNames += std::format("ctor@{}:{}|",
                                std::distance(candidate.Parameters.begin(), candidateParamItr),
                                candidateParamItr->TypeName);
                        }
                    }
                    // Mirror of the line above in the conversion-OPERATOR direction: a class
                    // value with an implicit 'operator bool' / 'operator int' binds a scalar
                    // parameter. Ranked strictly below every standard sequence (see Ranked).
                    else if (bool needsStandard = false;
                        !cxxReceiverParam && !arg.TypeAndValue.Pointer
                        && !ScoreCxxConversionOperatorArgument(
                                arg, *candidateParamItr, !candidate.IsCxx, needsStandard, userConversions,
                                userConversionCost, userConversionNames).empty())
                        result = 1;
                    else if (coreUniqueAddressToRawSlot)
                        result = 1;
                    else if (coreUniqueValueReceiver || rawPointerToCoreUnique || coreUniqueToRawPointer
                        || coreUniqueOutParam
                        || IsStackValueToCoreUniqueInterface(arg, tmpParam))
                        result = 0;
                    else if (tmpParamPointerRef.IsReference
                        && tmpArg.Pointer)
                    {
                        result = 0;
                        const bool hasByValueTwin = HasEquivalentCxxByValuePointerCandidate(
                            candidates, paramIndex, *candidateParamItr);
                        if (!hasByValueTwin)
                            refPtrConstMismatches += CxxRefToPointerScore(
                                arg, tmpParamPointerRef.IsConstReference);
                    }
                    // `T *&&` takes the pointer VALUE through a temporary slot, so it binds a
                    // pointer rvalue whose pointee type matches the referred pointer.
                    else if (candidate.IsCxx && candidateParamItr->IsRvalueRef
                        && candidateParamItr->ElemPointer && tmpArg.Pointer
                        && IsCxxRvalueReferenceArgument(arg))
                    {
                        auto referent = *candidateParamItr;
                        referent.ElemPointer = false;
                        referent.Pointer = true;
                        referent.PointerDepth = 1;
                        referent.IsAlias = false;
                        referent.IsRvalueRef = false;
                        result = arg.BaseType != nullptr && GetType(referent) == arg.BaseType
                            ? 0 : -1;
                        if (result < 0 && arg.IsExplicitMove
                            && (tmpArg.TypeName.empty() || tmpArg.TypeName == referent.TypeName))
                            result = 0;
                    }
                    if (candidate.IsCxx && !tmpArg.Pointer
                        && !candidateParamItr->IsCxxRefToPointer)
                    {
                        std::string argSpelling;
                        std::string paramSpelling;
                        const bool sameCxxSpelling =
                            CxxSpellingForCflatType(tmpArg.TypeName, argSpelling)
                            && CxxSpellingForCflatType(tmpParam.TypeName, paramSpelling)
                            && SqueezeCxxSpelling(argSpelling) == SqueezeCxxSpelling(paramSpelling);
                        const bool sameCxxStdString = tmpArg.TypeName == "std.string"
                            && (tmpParam.TypeName == "string" || tmpParam.TypeName == "void");
                        if (sameCxxSpelling || sameCxxStdString)
                            result = candidateParamItr->IsAlias
                                ? (argIsCxxRvalue ? 1 : 0)
                                : (argIsCxxRvalue ? 0 : 1);
                        // `iterator -> const_iterator`: implicit (1), never perfect, so an
                        // exactly-typed overload of the same member still wins.
                        else if (IsCxxConstAddedPointerSpecialization(argSpelling, paramSpelling)
                            && HasIdenticalCxxRecordLayout(tmpArg.TypeName, tmpParam.TypeName))
                        {
                            result = 1;
                            constAddedConversions += constAddedBindingCost(
                                arg, *candidateParamItr, candidate.IsCxx);
                        }
                    }
                    // A contiguous C++ range converts to a CFlat view only after exact matches
                    // and native view bindings have had the chance to win.
                    if (result < 0 && !candidate.IsCxx
                        && IsCxxContiguousViewSource(arg, *candidateParamItr))
                        result = 1;
                    // A pointer is not a number (ruling 2026-09-26): the arms below compare only
                    // the pointee name, so `i8*` must not reach `i128` by integer width.
                    const bool pointerToArithmetic = (tmpArg.Pointer || tmpArg.ElemPointer)
                        && !tmpParam.Pointer && !tmpParam.ElemPointer && !tmpParam.IsAlias
                        && !tmpParam.IsRvalueRef && !tmpParam.IsArrayView && !tmpParam.IsInterface
                        && !tmpParam.IsFunctionPointer && !tmpParam.IsSimd
                        && tmpParam.ConstArraySize == 0 && tmpParam.TypeName != "bool"
                        && (tmpParam.IsInteger() != -1 || tmpParam.IsFloatingPoint() != -1);
                    if (result < 0 && pointerToArithmetic)
                        ;
                    else if (result < 0 && tmpArg.IsTypeMatch(tmpParam))
                        result = 0;
                    // A C++ lvalue reference is represented as an alias value in CFlat. A
                    // derived lvalue binds to a public base reference by a standard conversion;
                    // lower it from the derived object's storage with the base offset. `Base&&`
                    // takes the same binding for a proven rvalue (the rank site agrees).
                    else if (!tmpParam.ElemPointer
                             && IsCxxDerivedToBaseReferenceBinding(tmpArg, tmpParam, arg))
                        result = 1;
                    // M6 - a pointer to a C++ class binds to a parameter typed as a PUBLIC base
                    // of it, with the base subobject offset added at the call. Scored as an
                    // implicit conversion so an exact-type overload always wins.
                    else if (IsCxxDerivedToBasePointer(tmpArg, tmpParam))
                        result = 1;
                    // A virtual base is a derived-to-base conversion too; clang lowers it.
                    else if (IsCxxDerivedToClangBasePointer(tmpArg, tmpParam))
                        result = 1;
                    else if (tmpArg.IsTypePromotion(tmpParam))
                    {
                        // Positive = widening promotion (valid but non-perfect). Integer promotions
                        // report the source bit width; a floating-point promotion (float -> double)
                        // is not an integer, so IsInteger() returns -1 - use 1 so float -> double
                        // still scores as a valid promotion instead of a spurious no-match.
                        int bits = tmpArg.IsInteger();
                        result = (bits != -1) ? bits : 1;
                    }
                    else
                    {
                        // Same signedness group: int<->i32, long<->i64, char<->i8, etc.
                        // Same width  -> perfect match (result=0): int==i32, long==i64.
                        // Diff width  -> implicit conversion (result=1): i64->int, etc.
                        int myBits = tmpArg.IsInteger();
                        int otherBits = tmpParam.IsInteger();
                        bool myUnsigned = tmpArg.IsUnsignedInteger() != -1;
                        bool otherUnsigned = tmpParam.IsUnsignedInteger() != -1;
                        if (myBits != -1 && otherBits != -1 && myUnsigned == otherUnsigned)
                            result = (myBits == otherBits) ? 0 : 1;

                        // Unsigned source into a signed param at equal or greater width is a safe
                        // implicit conversion (e.g. u8 -> int, u64 -> i64); Upconvert zero-extends.
                        if (result < 0 && myBits != -1 && otherBits != -1 && myUnsigned && !otherUnsigned && myBits <= otherBits)
                            result = 1;

                        if (result < 0)
                        {
                            int myFP = tmpArg.IsFloatingPoint();
                            int otherFP = tmpParam.IsFloatingPoint();
                            if (myFP != -1 && otherFP != -1)
                                result = (myFP == otherFP) ? 0 : 1;
                        }

                        // Any pointer type is implicitly convertible to void*. Deliberately NOT
                        // gated on the argument's function-ness: `function<T>*` is the ADDRESS of a
                        // slot, i.e. data. The gate that refuses a function-pointer VALUE is in the
                        // empty-TypeName branch below - the shape such a value actually arrives in.
                        if (result < 0
                            && (arg.TypeAndValue.Pointer
                                || (arg.TypeAndValue.ConstArraySize > 0 && !arg.TypeAndValue.IsArrayView
                                    && !arg.TypeAndValue.IsSimd))
                            && candidateParamItr->Pointer && candidateParamItr->TypeName == "void")
                        {
                            result = 0;
                        }

                        // Interface upcast using original names (interfaces are not enums).
                        // Handles both struct->interface (value) and struct*->interface (pointer).
                        if (result < 0 && candidateParamItr->IsInterface &&
                            !arg.TypeAndValue.IsInterface &&
                            StructImplementsInterface(arg.TypeAndValue.TypeName, candidateParamItr->TypeName))
                        {
                            result = 0;
                        }

                        // Derived interface -> parent interface (IButton arg to an IElement param).
                        // Implicit (1), not perfect, so an exact same-interface overload still wins.
                        if (result < 0 && candidateParamItr->IsInterface && arg.TypeAndValue.IsInterface &&
                            InterfaceInheritsFrom(arg.TypeAndValue.TypeName, candidateParamItr->TypeName))
                        {
                            result = 1;
                        }

                        // Lone view candidate refused on its element: let the pair through so the
                        // element gate at the call site spells the real reason (q13 sibling below).
                        if (result < 0 && candidates.size() == 1
                            && arg.TypeAndValue.IsArrayView && candidateParamItr->IsArrayView
                            && !candidateParamItr->IsInterface)
                            result = 0;

                        // A C++ `const T&` scalar parameter reached by a DIFFERENT scalar type
                        // (a `char` local into `const int&`) converts to the referent and binds it.
                        // An int into `const double&` / `const bool&` is no upconvert of the
                        // lowered type, but clang materializes the converted temporary: the scalar
                        // table's Widen arm (the same one the unnamed branch below uses) decides it.
                        if (result < 0 && !tmpArg.Pointer)
                        {
                            TypeAndValue constRefReferent;
                            if (CxxConstScalarRefReferent(tmpParam, constRefReferent)
                                && (CompareUpconvert(GetType(tmpArg), GetType(constRefReferent)) >= 0
                                    || ClassifyScalarArgConversion(arg, constRefReferent)
                                        == ScalarArgConversion::Widen
                                    || (candidate.IsCxx && CxxOperatorFloatRuleAccepts(arg, constRefReferent))))
                            {
                                result = 1;
                                constRefReferentArm = true;
                                constRefReferentIdentity = IntegerParameterIdentity(constRefReferent);
                            }
                        }
                    }
                    // A TYPED class pointer binding 'void*' is a pointer conversion in C++, never
                    // an exact match, so the overload spelling the pointee wins the tie.
                    if (result == 0 && candidates.size() > 1 && candidateParamItr->Pointer
                        && !candidateParamItr->ElemPointer && candidateParamItr->TypeName == "void"
                        && tmpArg.Pointer && !tmpArg.ElemPointer && IsDataStructure(tmpArg.TypeName))
                        result = 1;
                }
                else
                {
                    const std::string inferredTypeName = arg.TypeAndValue.TypeName.empty()
                        ? arg.InferSourceTypeName : arg.TypeAndValue.TypeName;
                    std::string inferredSpelling;
                    std::string parameterSpelling;
                    const bool sameCxxSpelling = candidate.IsCxx
                        && !inferredTypeName.empty()
                        && CxxSpellingForCflatType(inferredTypeName, inferredSpelling)
                        && CxxSpellingForCflatType(candidateParamItr->TypeName, parameterSpelling)
                        && SqueezeCxxSpelling(inferredSpelling)
                            == SqueezeCxxSpelling(parameterSpelling);
                    const bool sameCxxValue = sameCxxSpelling && !candidateParamItr->IsAlias;
                    const bool sameCxxReference = sameCxxSpelling && candidateParamItr->IsAlias;
                    // Twin of the named-TypeName arm: same template, const added to a pointer
                    // template argument. Reached when the argument carries no CFlat TypeName.
                    const bool constAddedCxxSpelling = !sameCxxSpelling && candidate.IsCxx
                        && IsCxxConstAddedPointerSpecialization(inferredSpelling, parameterSpelling)
                        && HasIdenticalCxxRecordLayout(inferredTypeName,
                                                       candidateParamItr->TypeName);
                    const bool stringLiteralCharPointer = (candidateParamItr->Pointer
                        || candidateParamItr->PointerDepth > 0)
                        && candidateParamItr->TypeName == "char"
                        && arg.BaseType != nullptr && arg.BaseType->isPointerTy()
                        && (arg.IsRvalue || arg.IsStringLiteral || isStringLiteralValue(arg.Primary));
                    auto candidateParam = GetType(*candidateParamItr);
                    if (constAddedCxxSpelling)
                    {
                        result = 1;
                        constAddedConversions += constAddedBindingCost(
                            arg, *candidateParamItr, candidate.IsCxx);
                    }
                    else if (sameCxxValue)
                        result = IsCxxRvalueReferenceArgument(arg) ? 0 : 1;
                    else if (sameCxxReference)
                        result = IsCxxRvalueReferenceArgument(arg) ? 1 : 0;
                    else if (stringLiteralCharPointer)
                        result = 0;
                    else if (candidate.IsCxx && candidateParamItr->IsRvalueRef
                        && candidateParamItr->ElemPointer
                        && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary))
                        result = 0;
                    else if (candidate.IsCxx && candidateParamItr->IsRvalueRef
                        && candidateParamItr->ElemPointer && arg.BaseType != nullptr
                        && arg.BaseType->isPointerTy()
                        && IsCxxRvalueReferenceArgument(arg))
                    {
                        auto referent = *candidateParamItr;
                        referent.ElemPointer = false;
                        referent.Pointer = true;
                        referent.PointerDepth = 1;
                        referent.IsAlias = false;
                        referent.IsRvalueRef = false;
                        result = GetType(referent) == arg.BaseType ? 0 : -1;
                        if (result < 0 && arg.IsExplicitMove)
                            result = 0;
                    }
                    else if (candidate.IsCxx && candidateParamItr->IsRvalueRef
                        && candidateParamItr->ElemPointer && arg.IsExplicitMove)
                        result = 0;
                    else if (candidateParamItr->IsRvalueRef && !arg.TypeAndValue.Pointer)
                    {
                        // A primitive foreign rvalue reference is represented as T* at the ABI
                        // boundary, but a call result may carry only its lowered scalar type.
                        auto valueParam = *candidateParamItr;
                        valueParam.Pointer = false;
                        valueParam.ElemPointer = false;
                        valueParam.PointerDepth = 0;
                        result = CompareUpconvert(arg.BaseType, GetType(valueParam));
                        // A scalar rvalue reference binds a converted temporary like const T&.
                        const TypeAndValue rvalueReferent = ScalarArgumentReferent(*candidateParamItr);
                        if (candidate.IsCxx && result < 0 && rvalueReferent.TypeName != "bool"
                            && ClassifyScalarArgConversion(arg, rvalueReferent) == ScalarArgConversion::Widen)
                        {
                            result = 1;
                            constRefReferentArm = true;
                            constRefReferentIdentity = IntegerParameterIdentity(rvalueReferent);
                        }
                    }
                    else if (TypeAndValue truthReferent;
                             candidate.IsCxx && ArgumentIsCodeValue(arg, arg.CastOccurrenceId)
                             && CxxConstScalarRefReferent(*candidateParamItr, truthReferent)
                             && truthReferent.TypeName == "bool")
                        // A function value binds a `const bool&` through its truth (clang's boolean conversion).
                        result = 1;
                    else if (TypeAndValue constRefReferent;
                             !arg.TypeAndValue.Pointer
                             && CxxConstScalarRefReferent(*candidateParamItr, constRefReferent))
                    {
                        // A `const T&` scalar binds a temporary: score the REFERENT by the scalar table.
                        // Widen is a converted temporary; argument lowering materializes it.
                        if (candidate.IsCxx && CxxOperatorFloatRuleAccepts(arg, constRefReferent))
                            result = 1;
                        else if (const ScalarArgConversion conv = ClassifyScalarArgConversion(arg, constRefReferent);
                            conv == ScalarArgConversion::Exact || conv == ScalarArgConversion::Widen)
                            result = conv == ScalarArgConversion::Exact ? 0 : 1;
                        else
                            result = -1;
                        if (result >= 0)
                        {
                            constRefReferentArm = true;
                            constRefReferentIdentity = IntegerParameterIdentity(constRefReferent);
                        }
                    }
                    else
                    {
                        const size_t paramIndex = std::distance(
                            candidate.Parameters.begin(), candidateParamItr);
                        const CxxPointerReferenceInfo pointerRef = candidate.IsCxx
                            && arg.TypeAndValue.Pointer && !(candidate.IsMethod && paramIndex == 0)
                            ? CxxPointerReferenceProperties(candidate, paramIndex, *candidateParamItr)
                            : CxxPointerReferenceInfo{};
                        const bool refToPointerBind = pointerRef.IsReference
                            && arg.TypeAndValue.Pointer;
                        if (refToPointerBind)
                        {
                            if (!HasEquivalentCxxByValuePointerCandidate(
                                    candidates, paramIndex, *candidateParamItr))
                                refPtrConstMismatches += CxxRefToPointerScore(
                                    arg, pointerRef.IsConstReference);
                        }
                        result = refToPointerBind
                            ? 0 : CompareUpconvert(arg.BaseType, candidateParam);
                    }
                    if (SpellType(*this, *candidateParamItr) == "char*"
                        && arg.BaseType != nullptr && arg.BaseType->isPointerTy()
                        && (arg.IsStringLiteral || isStringLiteralValue(arg.Primary)))
                        result = 0;
                    if (IsRawPointerToCoreUnique(arg, *candidateParamItr))
                        result = 0;
                    // A class pointer may have no TypeName on the call value; its source
                    // spelling survives in InferSourceTypeName. Keep void* below that pointer.
                    if (result == 0 && candidates.size() > 1 && arg.TypeAndValue.Pointer
                        && candidateParamItr->Pointer && !candidateParamItr->ElemPointer
                        && candidateParamItr->TypeName == "void"
                        && IsDataStructure(inferredTypeName))
                        result = 1;
                    const size_t paramIndex = std::distance(candidate.Parameters.begin(), candidateParamItr);
                    const bool cxxByValueParam = candidate.IsCxx
                        && ((paramIndex < candidate.Recipe.paramSlots.size()
                             && candidate.Recipe.paramSlots[paramIndex].kind == AbiSlot::ByVal)
                            || (candidates.size() > 1
                                && [&] {
                                    const size_t sourceTemplate = arg.TypeAndValue.TypeName.find('$');
                                    const size_t targetTemplate = candidateParamItr->TypeName.find('$');
                                    return sourceTemplate != std::string::npos
                                        && targetTemplate != std::string::npos
                                        && !candidateParamItr->Pointer && !candidateParamItr->IsAlias
                                        && !candidateParamItr->IsRvalueRef
                                        && IsCxxRecord(candidateParamItr->TypeName);
                                }()));
                    const bool cxxIndirectValueParam = candidate.IsCxx
                        && candidate.CxxAbi.valid
                        && paramIndex < candidate.CxxAbi.params.size()
                        && candidate.CxxAbi.params[paramIndex].kind == cflat_cinterop::RawAbiSlot::Indirect;
                    // C++ never applies a USER-DEFINED conversion to the implicit object
                    // argument of a member call ([over.match.funcs]): `x.slice(0)` must not
                    // convert x into some other class that happens to have a `slice` member.
                    const bool cxxReceiverParam = candidate.IsCxx && candidate.IsMethod
                                               && paramIndex == 0;
                    if (!cxxReceiverParam && !pointerShadowedByBool(arg, paramIndex)
                        && (CanImplicitlyConstructCxxClass(arg, *candidateParamItr,
                                cxxByValueParam || cxxIndirectValueParam, candidates.size() > 1)
                            || (!candidate.IsCxx
                                && CflatClassParamCopyInitsByCtorTemplate(arg, *candidateParamItr))
                            || (nativeConvertingCtorArgs_ && !candidate.IsCxx
                                && NativeConvertingCtorArgument(arg, *candidateParamItr))))
                    {
                        result = 1;
                        if (candidate.IsCxx)
                        {
                            ++userConversions;
                            userConversionForArgument = true;
                        }
                        else
                        {
                            // A CFlat callee's converting ctor is a user conversion too: two through
                            // different classes tie (ambiguous), a standard sequence beats it.
                            ++userConversions;
                            userConversionNames += std::format("ctor@{}:{}|",
                                std::distance(candidate.Parameters.begin(), candidateParamItr),
                                candidateParamItr->TypeName);
                        }
                    }
                    // Opaque pointers scored the class REFERENCE a match above; with a `bool`
                    // sibling C++ takes the standard conversion, so this candidate is not it.
                    else if (!cxxReceiverParam && candidateParamItr->IsAlias
                        && IsCxxRecord(candidateParamItr->TypeName)
                        && pointerShadowedByBool(arg, paramIndex))
                        result = -1;
                    // Mirror of the line above in the conversion-OPERATOR direction: a class
                    // value with an implicit 'operator bool' / 'operator int' binds a scalar
                    // parameter. Ranked strictly below every standard sequence (see Ranked).
                    else if (bool needsStandard = false;
                        !cxxReceiverParam && !arg.TypeAndValue.Pointer
                        && !ScoreCxxConversionOperatorArgument(
                                arg, *candidateParamItr, !candidate.IsCxx, needsStandard, userConversions,
                                userConversionCost, userConversionNames).empty())
                        result = 1;

                    // A direct integer literal zero is a C++ null pointer constant. It is a
                    // conversion, below nullptr and pointer identity matches.
                    if (result < 0 && candidateParamItr->Pointer
                        && !candidateParamItr->IsArrayView
                        && (!candidate.IsCxx || CxxSpellingHasPointerTarget(
                            CxxReferenceParameterSpelling(candidate, paramIndex)))
                        && !CxxArrayReferenceSpelling(candidate, paramIndex)
                        && (!IsCxxReferenceParameter(candidate, paramIndex)
                            || CxxReferenceAllowsNullPointerConversion(*candidateParamItr,
                                CxxReferenceParameterSpelling(candidate, paramIndex)))
                        && IsNullPointerConstantArgument(arg, candidate.IsCxx))
                    {
                        result = 1;
                        ++nullPointerConversions;
                    }

                    /*
                     * A function pointer or closure VALUE does not implicitly convert to a DATA
                     * pointer of any pointee - it is code, not data, and ISO C has no
                     * function-to-object-pointer conversion either. Without this a candidate
                     * refuted on its SIGNATURE silently rebound onto a pointer-absorbing sibling.
                     * This branch is where such a value arrives: the call-argument loop copies its
                     * signature but deliberately leaves TypeName empty, and opaque pointers then
                     * make CompareUpconvert accept it against any pointer parameter alike.
                     *
                     * Only the plain-VALUE shape is refused, decided by the same helper the funcptr
                     * arm uses: a `function<T>*` is the ADDRESS of a slot and a `function<T>[N]`
                     * decays to one, and both are plain data pointers that must keep converting.
                     */
                    bool argIsCodeValue = ArgumentIsCodeValue(arg, arg.CastOccurrenceId);

                    // The pointee is never itself a function-pointer type here: the funcptr arm
                    // above claims every such parameter whenever the argument is code.
                    // A C++ `const bool&` takes a function value as its truth (clang's boolean conversion).
                    TypeAndValue constBoolReferent;
                    const bool boolTruthParam = candidate.IsCxx
                        && CxxConstScalarRefReferent(*candidateParamItr, constBoolReferent)
                        && constBoolReferent.TypeName == "bool";
                    if (result >= 0 && candidateParamItr->Pointer && argIsCodeValue && !boolTruthParam
                        && !arg.IsStringLiteral && !isStringLiteralValue(arg.Primary))
                        result = -1;

                    // Opaque pointers erase array element depth in CompareUpconvert. Reject only
                    // a recorded mismatch so exact-depth view overloads can win.
                    if (result >= 0 && candidates.size() > 1
                        && (arg.TypeAndValue.IsArrayView || arg.TypeAndValue.ConstArraySize > 0)
                        && candidateParamItr->IsArrayView
                        && arg.TypeAndValue.ElementPointerDepth()
                            != candidateParamItr->ElementPointerDepth())
                        result = -1;

                    // Same blindness for the ELEMENT identity: an 'int[4]' argument scored perfect
                    // on 'double[]' too. Implicit only, so the matching-element overload wins.
                    if (result == 0 && candidates.size() > 1 && candidateParamItr->IsArrayView
                        && !candidateParamItr->IsInterface
                        && (arg.TypeAndValue.IsArrayView || arg.TypeAndValue.ConstArraySize > 0)
                        && !arg.InferSourceTypeName.empty() && !candidateParamItr->TypeName.empty()
                        && CanonicalPrimitiveTypeName(arg.InferSourceTypeName)
                            != CanonicalPrimitiveTypeName(candidateParamItr->TypeName))
                        result = 1;

                    // Opaque pointers make every pointer pair look identical to CompareUpconvert.
                    // An argument whose CFlat type is unknown (empty TypeName - primitive pointers
                    // like '&boolVar') binding to a pointer-to-struct parameter is only an IMPLICIT
                    // match, never a perfect one: a perfect match here would let a method's 'this'
                    // swallow any pointer in a free call (e.g. readLine(&eof) resolving to
                    // File.readLine with the bool* as 'this') and beat the exact free overload.
                    // nullptr stays a perfect match for any pointer parameter.
                    if (result == 0 && candidateParamItr->Pointer
                        && IsDataStructure(candidateParamItr->TypeName)
                        && arg.BaseType && arg.BaseType->isPointerTy()
                        && !(arg.Primary && llvm::isa<llvm::ConstantPointerNull>(arg.Primary)))
                        result = 1;

                    // Interface upcast: struct value (TypeName empty, BaseType is struct) to interface param
                    if (result < 0 && candidateParamItr->IsInterface && arg.BaseType)
                    {
                        if (auto* st = llvm::dyn_cast<llvm::StructType>(arg.BaseType))
                        {
                            auto structName = st->getName().str();
                            if (!structName.empty() && StructImplementsInterface(structName, candidateParamItr->TypeName))
                                result = 0;
                        }
                    }
                    // Implicit char* -> string coercion: string literal or char* passed to a string param.
                    // A code value is refused here for the same reason as the pointer gate above -
                    // it lowered to `operator string(char*)` reading the callee's machine code.
                    // Another proven data pointer would be read as text (PTRCONST).
                    if (result < 0 && candidateParamItr->TypeName == "string" && !candidateParamItr->Pointer
                        && arg.BaseType && arg.BaseType->isPointerTy() && !argIsCodeValue
                        && !IsNonCharPointerValueIntoString(arg, *candidateParamItr))
                        result = 1;
                }

                // C++ converts any object pointer to bool by value, but does not bind that
                // pointer as a bool&. A const bool& instead binds a converted bool temporary.
                // Pointer-to-integer conversions remain forbidden at every C++ call site.
                bool pointerToBoolReference = false;
                bool pointerToNonConstClassReference = false;
                if (candidate.IsCxx && arg.TypeAndValue.Pointer)
                {
                    const bool addressOfObject = IsCxxAddressOfObjectArgument(arg);
                    TypeAndValue boolReferent;
                    const bool addressOfBool = IsCxxAddressOfReferent(arg, "bool");
                    const bool pointerValue = !addressOfBool;
                    const bool constBoolReference = CxxConstScalarRefReferent(
                        *candidateParamItr, boolReferent) && boolReferent.TypeName == "bool"
                        && pointerValue;
                    const bool boolByValue = candidateParamItr->TypeName == "bool"
                        && !candidateParamItr->Pointer && !candidateParamItr->IsAlias;
                    pointerToBoolReference = candidateParamItr->TypeName == "bool"
                        && candidateParamItr->Pointer && candidateParamItr->IsAlias
                        && !candidateParamItr->CxxConstRef() && !constBoolReference
                        && pointerValue;
                    const bool primitivePointerArg = arg.TypeAndValue.Pointer
                        && arg.TypeAndValue.TypeName.empty()
                        && IsPrimitiveTypeName(arg.InferSourceTypeName);
                    pointerToNonConstClassReference = candidateParamItr->Pointer
                        && candidateParamItr->IsAlias && !candidateParamItr->CxxConstRef()
                        && !candidateParamItr->IsRvalueRef
                        && !candidateParamItr->IsCxxRefToPointer
                        && IsCxxRecord(candidateParamItr->TypeName)
                        && primitivePointerArg;
                    if (constBoolReference)
                    {
                        result = 1;
                        constRefReferentArm = true;
                        constRefReferentIdentity = IntegerParameterIdentity(boolReferent);
                    }
                    else if (boolByValue)
                    {
                        result = 1;
                    }
                    else if (candidateParamItr->IsInteger() != -1
                        && candidateParamItr->TypeName != "bool"
                        && (!candidateParamItr->Pointer
                            || ((candidateParamItr->IsAlias || candidateParamItr->IsRvalueRef)
                                && !candidateParamItr->ElemPointer
                                && !candidateParamItr->IsCxxRefToPointer
                                && !IsCxxAddressOfReferent(arg, candidateParamItr->TypeName))))
                    {
                        result = -1;
                    }
                    if (pointerToBoolReference || pointerToNonConstClassReference)
                        result = -1;
                }

                // A typed zero literal (0UL) is a null pointer constant too: a standard conversion.
                if (result < 0 && candidate.IsCxx && candidateParamItr->Pointer
                    && !candidateParamItr->IsArrayView
                    && CxxSpellingHasPointerTarget(CxxReferenceParameterSpelling(candidate, paramIndex))
                    && !CxxArrayReferenceSpelling(candidate, paramIndex)
                    && (!IsCxxReferenceParameter(candidate, paramIndex)
                        || CxxReferenceAllowsNullPointerConversion(*candidateParamItr,
                            CxxReferenceParameterSpelling(candidate, paramIndex)))
                    && IsNullPointerConstantArgument(arg, true))
                {
                    result = 1;
                    ++nullPointerConversions;
                }

                // CFlat call sites do not treat integer zero literals as pointer constants.
                // Keep that rule for C++ pointer-to-array parameters after ABI lowering.
                auto* integerLiteral = llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary);
                const std::string zeroPointerParamSpelling = candidate.IsCxx
                    ? CxxReferenceParameterSpelling(candidate, paramIndex) : std::string();
                const size_t zeroPointerParamClose = zeroPointerParamSpelling.find(")[");
                const size_t zeroPointerParamOpen = zeroPointerParamClose == std::string::npos
                    ? std::string::npos : zeroPointerParamSpelling.rfind('(', zeroPointerParamClose);
                const bool zeroPointerToArrayParam = zeroPointerParamOpen != std::string::npos
                    && zeroPointerParamSpelling.substr(zeroPointerParamOpen + 1,
                        zeroPointerParamClose - zeroPointerParamOpen - 1).find('*') != std::string::npos;
                if (result >= 0 && candidate.IsCxx && candidateParamItr->Pointer
                    && zeroPointerToArrayParam && !arg.IsCxxMacroGlobal
                    && !arg.LiteralIdentity.empty() && integerLiteral != nullptr
                    && integerLiteral->isZero())
                    result = -1;
                // A C++ pointer-to-array parameter takes an address of its own bound only (clang
                // refuses `int (*)[3]` for `int (*)[2]`).
                if (result >= 0 && candidate.IsCxx && candidateParamItr->Pointer)
                {
                    const uint64_t paramBound = CxxPointerToArrayBound(
                        CxxReferenceParameterSpelling(candidate, paramIndex));
                    // A multi-dimensional argument decays to a row pointer whose bound is not
                    // its outer extent; only a one-dimensional fixed array is compared here.
                    const auto* argArrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(arg.BaseType);
                    const bool multiDimensional = !arg.TypeAndValue.ConstInnerDimensions.empty()
                        || (argArrayType != nullptr
                            && llvm::isa<llvm::ArrayType>(argArrayType->getElementType()));
                    const uint64_t argBound = multiDimensional ? 0
                        : arg.TypeAndValue.ConstArraySize > 0 ? arg.TypeAndValue.ConstArraySize
                        : argArrayType != nullptr ? argArrayType->getNumElements() : 0;
                    if (paramBound != 0 && argBound != 0 && argBound != paramBound)
                        result = -1;
                }

                // Macro values are prvalues in C++, so their CFlat backing global cannot make a
                // non-null macro viable by taking its address for a pointer parameter.
                if (result >= 0 && candidate.IsCxx
                    && candidateParamItr->Pointer && !candidateParamItr->IsArrayView
                    && CxxSpellingHasPointerTarget(
                        CxxReferenceParameterSpelling(candidate, paramIndex))
                    && IsCxxNonNullMacroRvalue(arg))
                    result = -1;

                /*
                 * Depth OVERRIDES both branches above, because both re-granted a pair the depth
                 * gates refuse: the named branch's numeric fallback scores `int**` against `int*`
                 * as one 32-bit "int", and the empty-TypeName branch sees only opaque pointers.
                 * Same predicate IsTypeMatch uses, so it refuses exactly what that refuses.
                 */
                // A reference-to-pointer parameter keeps the referred pointer's depth for
                // overload resolution; only its ABI lowering adds the reference slot.
                // A C++ `T*&&` carries the reference as its second level, so depth is judged
                // against the REFERENT; a flagged `T**&&` is already stored at its referent depth.
                TypeAndValue depthParam = *candidateParamItr;
                if (candidate.IsCxx && depthParam.IsRvalueRef && depthParam.ElemPointer
                    && !depthParam.IsCxxRefToPointer)
                {
                    depthParam.ElemPointer = false;
                    depthParam.PointerDepth = 1;
                }
                if (result >= 0 && !coreUniqueAddressToRawSlot
                    && !(candidate.IsCxx && IsCxxNullTypedArgument(arg))
                    && arg.ArgumentPointerDepthRefuses(depthParam))
                    result = -1;

                // Constructor offers and conversion operators cannot re-grant a standard
                // pointer/reference mismatch rejected above.
                if (pointerToBoolReference || pointerToNonConstClassReference)
                    result = -1;
                // A string literal is an array lvalue: its decayed pointer is a prvalue, which a
                // C++ `T *&` cannot bind (clang refuses); only `T *const &` takes a temporary.
                // A generated wrapper's own `T *&` is a CFlat-side caller slot, not C++'s.
                const std::string pointerReferenceSpelling = candidate.IsCxx
                    ? CxxReferenceParameterSpelling(candidate, paramIndex) : std::string();
                CxxReferenceKind pointerReferenceKind = CxxReferenceKind::None;
                CxxSpellingWithoutRef(pointerReferenceSpelling, &pointerReferenceKind);
                if (result >= 0 && candidate.IsCxx && !candidate.UniqueName.starts_with("__cflat_")
                    && (candidateParamItr->IsCxxRefToPointer
                        || pointerReferenceKind == CxxReferenceKind::RefToPointer)
                    && !candidateParamItr->IsRvalueRef
                    && !CxxParamIsConstPointerReference(pointerReferenceSpelling, *candidateParamItr)
                    && ((arg.IsStringLiteral || isStringLiteralValue(arg.Primary))
                        || IsCxxFixedArrayArgument(arg)))
                    result = -1;

                // The one scalar table (rulings 2026-09-04, 2026-10-09): Narrow and EnumMismatch are
                // refused; a C++ by-value parameter also takes Widen. Bool keeps its own arm.
                if (!arg.TypeAndValue.Pointer && !candidateParamItr->Pointer
                    && !candidateParamItr->IsAlias && !candidateParamItr->IsRvalueRef
                    && arg.IsTupleLiteral
                    && MangledBase(ResolveTypeAlias(arg.TypeAndValue.TypeName)) == "tuple"
                    && MangledBase(ResolveTypeAlias(candidateParamItr->TypeName)) == "tuple")
                {
                    const auto tupleCostResult = tupleConversionCost(arg, *candidateParamItr,
                        candidate.IsCxx);
                    tuplePair = true;
                    tupleCost = tupleCostResult.value_or(-1);
                    result = tupleCost < 0 ? -1 : tupleCost == 0 ? 0 : 1;
                }
                // simd identity is element + lane count: a simd argument binds only a simd parameter
                // of the same shape, and never converts to a scalar (scalar -> simd is unchanged).
                const TypeAndValue& simdArg = arg.TypeAndValue;
                const TypeAndValue& simdParam = *candidateParamItr;
                if (simdArg.IsSimd && !simdArg.Pointer && !simdArg.ElemPointer
                    && !simdParam.Pointer && !simdParam.ElemPointer)
                {
                    const bool sameShape = simdParam.IsSimd
                        && CanonicalPrimitiveTypeName(simdArg.TypeName)
                            == CanonicalPrimitiveTypeName(simdParam.TypeName)
                        && simdArg.SimdLanes == simdParam.SimdLanes;
                    const bool scalarParam = simdParam.IsInteger() != -1
                        || simdParam.IsUnsignedInteger() != -1 || simdParam.IsFloatingPoint() != -1;
                    if (sameShape)
                    {
                        if (result < 0) result = 0;
                    }
                    else if (simdParam.IsSimd || scalarParam)
                        result = -1;
                }
                const ScalarArgConversion scalarConv = tuplePair
                    ? ScalarArgConversion::NotScalar
                    : ClassifyScalarArgConversion(arg, ScalarArgumentReferent(*candidateParamItr));
                // An int built from narrow operands binds the narrow parameter as a conversion (C 6.3.1.3):
                // viable, ranked below an exact int overload by RankIntegerConversion.
                if (result < 0 && scalarConv == ScalarArgConversion::PromotedNarrow)
                    result = 1;
                // A free `const T&` parameter is the pointer-shaped alias: judge its referent.
                const bool cxxFloatToInteger = candidate.IsCxx
                    && (!candidateParamItr->Pointer || candidateParamItr->CxxConstRef())
                    && (!candidateParamItr->IsAlias || candidateParamItr->CxxConstRef())
                    && !candidateParamItr->IsRvalueRef
                    && CxxOperatorFloatRuleAccepts(arg, ScalarArgumentReferent(*candidateParamItr));
                if (result >= 0 && (scalarConv == ScalarArgConversion::Narrow
                                    || scalarConv == ScalarArgConversion::EnumMismatch))
                    result = -1;
                if (cxxFloatToInteger && (scalarConv == ScalarArgConversion::Narrow
                                          || scalarConv == ScalarArgConversion::Exact))
                    result = 1;
                // double and long double lower alike, so the lowered types scored them perfect;
                // a floating Widen between them is a conversion, so the exact one wins.
                if (result == 0 && scalarConv == ScalarArgConversion::Widen
                    && FloatingBitsOfName(ScalarArgumentReferent(*candidateParamItr).TypeName) != -1)
                    result = 1;
                if (candidate.IsCxx && result < 0 && scalarConv == ScalarArgConversion::Widen
                    && !candidateParamItr->Pointer && candidateParamItr->TypeName != "bool")
                    result = 1;
                // A null pointer constant binds a C++ `const T&` / `T&&` scalar referent (clang materializes
                // a temporary); must run after the narrowing refusal above.
                TypeAndValue scalarReferenceType;
                scalarReferenceType.TypeName = CxxScalarNameOfSpelling(cxxParamSpelling);
                if (candidate.IsCxx && result < 0 && (cxxConstReference || cxxRvalueReference)
                    && scalarReferenceType.IsInteger() != -1
                    && IsNullPointerConstantArgument(arg, true))
                {
                    result = 1;
                    constRefReferentArm = true;
                    constRefReferentIdentity = IntegerParameterIdentity(scalarReferenceType);
                }

                const auto& originalArgType = arg.HasOriginalArgumentType
                    ? arg.OriginalArgumentType : arg.TypeAndValue;
                const bool fixedArrayArgumentType = !originalArgType.Pointer
                    && !originalArgType.IsArrayView && originalArgType.ConstInnerDimensions.empty()
                    && (originalArgType.ConstArraySize != 0
                        || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType));
                const std::string originalEnumName = fixedArrayArgumentType
                    ? ResolveEnumTypeName(originalArgType.TypeName.empty()
                        ? arg.InferSourceTypeName : originalArgType.TypeName)
                    : std::string();
                const bool fixedEnumArrayArgument = fixedArrayArgumentType && !originalEnumName.empty();
                // T85: the same predicate refuses C++ candidates; a lone candidate is refused too.
                if (IsUnrelatedPointeeArgument(arg, candidate, (size_t)std::distance(
                        candidate.Parameters.begin(), candidateParamItr)))
                    result = -1;
                // A native candidate whose parameter would discard the argument's const is not
                // viable (C++); removed while another is viable, else kept so the call reports #6.
                if (result >= 0 && !candidate.IsCxx
                    && !(candidate.IsMethod && candidateParamItr == candidate.Parameters.begin()))
                {
                    std::string from, to;
                    if (ConversionDiscardsConst(ArgumentPointerValue(arg), originalArgType,
                            *candidateParamItr, from, to,
                            ParameterHasExactLevels(candidate, *candidateParamItr),
                            !IsTypeParameterSpelledParameter(candidate, *candidateParamItr)))
                        constDiscardNotViable = true;
                    // Function types whose recorded pointee consts differ are distinct (no conversion).
                    if (FuncPtrPointeeConstDiffers(FuncPtrValueSignature(arg), *candidateParamItr, from, to))
                        constDiscardNotViable = true;
                }
                // `long*` vs the same-width `iN*` is accepted but never perfect, so an exactly
                // spelled overload (f(long*) vs f(i64*)) still wins.
                if (result == 0 && candidates.size() > 1 && originalArgType.Pointer
                    && candidateParamItr->Pointer
                    && CanonicalPrimitiveTypeName(ResolveTypeAlias(originalArgType.TypeName))
                        != CanonicalPrimitiveTypeName(ResolveTypeAlias(candidateParamItr->TypeName))
                    && (ResolveTypeAlias(originalArgType.TypeName) == "long"
                        || ResolveTypeAlias(originalArgType.TypeName) == "ulong"
                        || ResolveTypeAlias(candidateParamItr->TypeName) == "long"
                        || ResolveTypeAlias(candidateParamItr->TypeName) == "ulong"))
                    result = 1;

                // Integer -> bool IS legal, and lowers through CoerceToBoolCondition. Implicit
                // (1), never perfect, so an exactly-typed overload still wins.
                const bool cxxPointerToBool = candidate.IsCxx
                    && !IsCxxNullTypedArgument(arg) && !IsNullPointerConstantArgument(arg, candidate.IsCxx)
                    && !candidateParamItr->Pointer && !candidateParamItr->IsAlias
                    && !candidateParamItr->IsRvalueRef && candidateParamItr->TypeName == "bool"
                    && (arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer
                        || arg.TypeAndValue.IsFunctionPointer || arg.IsStringLiteral
                        // A stored `function<>` variable: the thin C pointer is its original type.
                        || (arg.HasOriginalArgumentType && arg.OriginalArgumentType.IsFunctionPointer
                            && arg.OriginalArgumentType.IsThinFnPtr())
                        || (!arg.TypeAndValue.IsArrayView
                            && (arg.TypeAndValue.ConstArraySize > 0
                                || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType))));
                if (!scopedEnumMismatch && result < 0
                    && (ArgumentConvertsToBoolParameter(arg, *candidateParamItr) || cxxPointerToBool))
                {
                    result = 1;
                    boolCoercions++;
                }
                // C++ has no implicit conversion from void* to an object pointer. The generic
                // type matcher treats two unrecognized pointer spellings as equivalent, so close
                // that path after all standard-conversion arms have been considered.
                const std::string argumentPointerName = arg.TypeAndValue.TypeName.empty()
                    ? arg.InferSourceTypeName : arg.TypeAndValue.TypeName;
                const bool argumentIsPointer = arg.TypeAndValue.Pointer
                    || (arg.BaseType != nullptr && arg.BaseType->isPointerTy());
                if (candidate.IsCxx && !IsCxxNullTypedArgument(arg)
                    && !IsNullPointerConstantArgument(arg, candidate.IsCxx)
                    && argumentIsPointer && argumentPointerName == "void"
                    && candidateParamItr->Pointer && candidateParamItr->TypeName != "void")
                    result = -1;
                if (!candidate.IsCxx && result == 0 && argumentIsPointer
                    && argumentPointerName == "void" && candidateParamItr->Pointer
                    && candidateParamItr->TypeName != "void")
                    result = 1;
                const std::string sourceEnum = !arg.TypeAndValue.TypeName.empty()
                    ? arg.TypeAndValue.TypeName : arg.InferSourceTypeName;
                const bool sourceIsEnum = arg.TypeAndValue.IsScopedEnum
                    || !arg.TypeAndValue.EnumBacking.empty()
                    || IsScopedEnumTypeName(sourceEnum) || !ResolveEnumTypeName(sourceEnum).empty()
                    || IsScopedEnumTypeName(arg.InferSourceTypeName)
                    || !ResolveEnumTypeName(arg.InferSourceTypeName).empty()
                    || (arg.HasOriginalArgumentType
                        && (arg.OriginalArgumentType.IsScopedEnum
                            || !arg.OriginalArgumentType.EnumBacking.empty()
                            || IsScopedEnumTypeName(arg.OriginalArgumentType.TypeName)
                            || !ResolveEnumTypeName(arg.OriginalArgumentType.TypeName).empty()));
                const std::string sourceEnumKey = ResolveEnumTypeName(sourceEnum);
                const std::string targetEnumKey = ResolveEnumTypeName(candidateParamItr->TypeName);
                const bool targetIsEnum = !targetEnumKey.empty()
                    || IsScopedEnumTypeName(candidateParamItr->TypeName)
                    || enumBackingTypes.count(candidateParamItr->TypeName) != 0;
                // C++: judged at a reference's referent (`const int&`, `int&&`), and an
                // `enum : bool` value to a bool parameter is a promotion too, not identity.
                const TypeAndValue enumTarget = candidate.IsCxx
                    ? ScalarArgumentReferent(*candidateParamItr) : *candidateParamItr;
                if (sourceIsEnum && !targetIsEnum && !enumTarget.Pointer
                    && !enumTarget.ElemPointer && !enumTarget.IsFunctionPointer
                    && (enumTarget.IsInteger() != -1
                        || (candidate.IsCxx && enumTarget.TypeName == "bool")))
                    enumToIntegerConversion = true;
                const bool exactEnumPointer = arg.TypeAndValue.Pointer && candidateParamItr->Pointer
                    && arg.TypeAndValue.ElemPointer == candidateParamItr->ElemPointer
                    && arg.TypeAndValue.PointerDepth == candidateParamItr->PointerDepth
                    && !sourceEnumKey.empty() && sourceEnumKey == targetEnumKey;
                if (candidate.IsCxx && sourceIsEnum
                    && (candidateParamItr->Pointer || candidateParamItr->IsFunctionPointer)
                    && !candidateParamItr->IsAlias && !candidateParamItr->IsRvalueRef
                    && !exactEnumPointer)
                    result = -1;
                // A scoped enum has no standard conversion here, but a clang-proved converting
                // ctor keeps the candidate viable; the mismatch only blocks the fallbacks above.
                if (scopedEnumMismatch && !cxxUserCtorConversion) result = -1;

                // Integer identity ranking (ruling 2026-09-10): only an identity-exact integer is a
                // perfect match. Never widens the viable set - it re-ranks what already binds.
                int integerCost = -1;
                int pointerCost = -1;
                if (tuplePair && tupleCost >= 0)
                    integerCost = tupleCost;
                if (result >= 0)
                {
                    // LLVM opaque pointers erase primitive pointee types. Preserve that identity
                    // for overload ranking so an exact T* beats other integer pointers, and a
                    // same-width mismatch beats a different-width mismatch. Binding remains
                    // viable: this only moves mismatches out of the perfect tier. C++ candidates
                    // only; native overloads keep CFlat's own pointer rules (i8* into char*).
                    const TypeAndValue& pointerParam = *candidateParamItr;
                    const TypeAndValue& pointerArg = arg.TypeAndValue;
                    const std::string pointerArgName = !pointerArg.TypeName.empty()
                        ? pointerArg.TypeName : arg.InferSourceTypeName;
                    if (candidate.IsCxx && pointerArg.Pointer && !pointerArg.ElemPointer
                        && pointerArg.PointerDepth <= 1
                        && pointerParam.Pointer && !pointerParam.ElemPointer
                        && !pointerParam.IsAlias && !pointerParam.IsRvalueRef
                        && !pointerParam.IsCxxRefToPointer && pointerParam.PointerDepth <= 1
                        && !pointerArgName.empty() && !pointerParam.TypeName.empty())
                    {
                        TypeAndValue argPointee;
                        argPointee.TypeName = pointerArgName;
                        TypeAndValue paramPointee;
                        paramPointee.TypeName = pointerParam.TypeName;
                        const int argBits = argPointee.IsInteger();
                        const int paramBits = paramPointee.IsInteger();
                        if (argBits > 0 && paramBits > 0)
                        {
                            const bool samePointee = CanonicalPrimitiveTypeName(pointerArgName)
                                == CanonicalPrimitiveTypeName(pointerParam.TypeName);
                            const bool sameSignedness = (argPointee.IsUnsignedInteger() != -1)
                                == (paramPointee.IsUnsignedInteger() != -1);
                            integerCost = samePointee ? 0
                                : argBits != paramBits ? kIntegerConversionCost
                                : sameSignedness ? 1 : 2;
                            if (integerCost != 0 && result == 0)
                                result = 1;
                        }
                    }
                    if (!candidate.IsCxx && candidates.size() > 1)
                    {
                        const int sourceDepth = pointerArg.ValuePointerDepth();
                        const std::string resolvedArgName = pointerArgName.empty()
                            ? std::string{} : ResolveTypeAlias(pointerArgName);
                        const std::string resolvedParamName = pointerParam.TypeName.empty()
                            ? std::string{} : ResolveTypeAlias(pointerParam.TypeName);
                        const bool objectPointer = (pointerArg.Pointer || pointerArg.ElemPointer)
                            && sourceDepth > 0 && !pointerArg.IsFunctionPointer
                            && !pointerArg.IsCxxNullptrT && !pointerArg.IsArrayView
                            && pointerArg.ConstArraySize == 0 && !IsNullPointerConstantArgument(arg)
                            && !resolvedArgName.empty()
                            && (resolvedArgName != "void" || sourceDepth != 1);
                        const bool arraySource = !pointerArg.IsSimd
                            && (pointerArg.IsArrayView || pointerArg.ConstArraySize > 0);
                        const bool originalArraySource = arg.HasOriginalArgumentType
                            && !arg.OriginalArgumentType.IsSimd
                            && (arg.OriginalArgumentType.IsArrayView
                                || arg.OriginalArgumentType.ConstArraySize > 0);
                        const bool pointerSource = objectPointer || arraySource || originalArraySource;
                        const bool voidCarrierTarget = pointerParam.Pointer && !pointerParam.ElemPointer
                            && pointerParam.ValuePointerDepth() == 1 && resolvedParamName == "void"
                            && !pointerParam.IsAlias && !pointerParam.IsRvalueRef
                            && !pointerParam.IsCxxRefToPointer && !pointerParam.IsFunctionPointer;
                        if (pointerSource && voidCarrierTarget && result >= 0)
                        {
                            pointerCost = 1;
                            if (result == 0) result = 1;
                        }
                        else if (pointerSource && result == 0 && !pointerParam.IsAlias
                            && !pointerParam.IsRvalueRef && !pointerParam.IsCxxRefToPointer
                            && !pointerParam.IsFunctionPointer
                            && (pointerParam.Pointer || pointerParam.IsArrayView)
                            && !resolvedArgName.empty() && resolvedArgName == resolvedParamName
                            && pointerArg.ElemPointer == pointerParam.ElemPointer
                            && (pointerArg.Pointer
                                ? pointerArg.ValuePointerDepth() == pointerParam.ValuePointerDepth()
                                : arraySource || originalArraySource))
                        {
                            pointerCost = 0;
                        }
                    }
                    // C++ candidates: char <-> i8/u8 pointees are refused (clang: char, signed char and
                    // unsigned char are distinct). Other C++ integer pointee mismatches are unchanged.
                    if (candidate.IsCxx && result >= 0 && pointerArg.Pointer && !pointerArg.ElemPointer
                        && pointerArg.PointerDepth <= 1 && pointerParam.Pointer && !pointerParam.ElemPointer
                        && pointerParam.PointerDepth <= 1 && !pointerArgName.empty()
                        && !pointerParam.TypeName.empty())
                    {
                        const std::string argBase = ResolveTypeAlias(pointerArgName);
                        const std::string paramBase = ResolveTypeAlias(pointerParam.TypeName);
                        if ((argBase == "char" && (paramBase == "i8" || paramBase == "u8"))
                            || (paramBase == "char" && (argBase == "i8" || argBase == "u8")))
                            result = -1;
                    }
                    // Native sets: int* into double* is not viable in C++, so f(void*) wins; integer
                    // pairs go through IsImplicitIntegerPointeePointerConversion (T80: floating too).
                    bool unrelatedPrimitivePointee = false;
                    if (!candidate.IsCxx && result >= 0 && candidates.size() > 1
                        && pointerArg.Pointer && !pointerArg.ElemPointer && pointerArg.PointerDepth <= 1
                        && !pointerArg.IsFunctionPointer && !pointerArg.IsCxxNullptrT
                        && !pointerArg.IsArrayView && pointerArg.ConstArraySize == 0
                        && pointerParam.Pointer && !pointerParam.ElemPointer
                        && pointerParam.PointerDepth <= 1 && !pointerParam.IsFunctionPointer
                        && !pointerParam.IsAlias && !pointerParam.IsArrayView
                        && !IsNullPointerConstantArgument(arg)
                        && !pointerArgName.empty() && !pointerParam.TypeName.empty())
                    {
                        TypeAndValue argPointee;
                        argPointee.TypeName = ResolveTypeAlias(pointerArgName);
                        TypeAndValue paramPointee;
                        paramPointee.TypeName = ResolveTypeAlias(pointerParam.TypeName);
                        const bool argFloat = argPointee.IsFloatingPoint() != -1;
                        const bool paramFloat = paramPointee.IsFloatingPoint() != -1;
                        if ((argFloat || paramFloat)
                            && argPointee.IsPrimitive() && paramPointee.IsPrimitive()
                            && argPointee.TypeName != "void" && paramPointee.TypeName != "void"
                            && argPointee.TypeName != paramPointee.TypeName
                            && !(argFloat && paramFloat
                                 && argPointee.IsFloatingPoint() == paramPointee.IsFloatingPoint()))
                            unrelatedPrimitivePointee = true;
                    }
                    const std::string argIdentity = IntegerArgumentIdentity(arg, candidate.IsCxx);
                    // A reference parameter has no identity of its own; the arms above supply the
                    // referent's, so `const int&` outranks `const long long&` for an int literal.
                    std::string paramIdentity = constRefReferentIdentity.empty()
                        ? (candidate.IsCxx
                            ? CxxIntegerParameterIdentity(candidate, paramIndex, *candidateParamItr)
                            : IntegerParameterIdentity(*candidateParamItr))
                        : constRefReferentIdentity;
                    // A floating referent has no integer identity, so its arm stayed unjudged (-1) and
                    // ranked best in the tiers. An integer argument converts to it: rank it as a conversion.
                    if (constRefReferentArm && constRefReferentIdentity.empty()
                        && FloatingBitsOfName(ScalarArgumentReferent(*candidateParamItr).TypeName) != -1)
                        paramIdentity = ScalarArgumentReferent(*candidateParamItr).TypeName;
                    if (!argIdentity.empty() && !paramIdentity.empty())
                    {
                        // An int built from narrow operands (`s + 1`) converts to a narrow parameter at the
                        // cost of the int->long widening, so f(short) and f(long) tie (clang: ambiguous).
                        const bool promotedNarrowArg = ClassifyScalarArgConversion(arg,
                            ScalarArgumentReferent(*candidateParamItr)) == ScalarArgConversion::PromotedNarrow;
                        integerCost = promotedNarrowArg
                            ? RankIntegerConversion("int", "long", candidate.IsCxx)
                            : RankIntegerConversion(argIdentity, paramIdentity, candidate.IsCxx);
                        result = integerCost == 0 ? 0 : 1;
                    }
                    if (unrelatedPrimitivePointee)
                        unrelatedPointeeNotViable = true;
                }
                // RULING: a `const T&` materialization is strictly WORSE than a by-value or
                // rvalue-ref candidate at the same conversion, and never a perfect match.
                if (constRefReferentArm)
                {
                    if (result == 0) result = 1;
                    if (integerCost >= 0) integerCost += 1;
                    if (result >= 0) constRefMaterializations++;
                }
                if (result >= 0 && candidate.IsCxx
                    && candidateParamItr != candidate.Parameters.end())
                {
                    const auto relation = CxxCandidatePointeeConstRelation(candidate,
                        (size_t)std::distance(candidate.Parameters.begin(), candidateParamItr),
                        arg, *candidateParamItr);
                    if (relation == CxxPointeeConstRelation::Adds
                        || relation == CxxPointeeConstRelation::Drops)
                        result = std::max(result, 1);
                }
                // CFlat permits a raw pointer to stand for the address of its pointee at a
                // C++ lvalue-reference parameter. Keep only the matching referent candidate.
                const bool pointerToReferent = originalArgType.Pointer
                    ? !originalArgType.ElemPointer && originalArgType.PointerDepth <= 1
                    : originalArgType.ConstArraySize > 0 && !originalArgType.ElemPointer;
                if (candidate.IsCxx && !candidate.IsMethod && pointerToReferent
                    && !userConversionForArgument)
                {
                    const std::string referenceSpelling = CxxReferenceParameterSpelling(
                        candidate, paramIndex);
                    const bool cxxReferenceParam = candidateParamItr->IsAlias
                        || candidateParamItr->IsRvalueRef
                        || referenceSpelling.find('&') != std::string::npos;
                    if (cxxReferenceParam && referenceSpelling.find("&&") == std::string::npos
                        && referenceSpelling.find('[') == std::string::npos
                        && referenceSpelling.find('*') == std::string::npos)
                    {
                        const std::string pointee = !originalArgType.TypeName.empty()
                            ? originalArgType.TypeName : arg.InferSourceTypeName;
                        if (!pointee.empty())
                        {
                            const std::string referent = candidateParamItr->TypeName;
                            const bool same = CanonicalPrimitiveTypeName(pointee)
                                == CanonicalPrimitiveTypeName(referent);
                            const bool derivedToBase = IsCxxRecord(pointee) && IsCxxRecord(referent)
                                && IsCxxBaseOf(referent, pointee);
                            const bool pointerToConstBool = referent == "bool"
                                && referenceSpelling.rfind("const ", 0) == 0;
                            if (!pointerToConstBool)
                            {
                                if (!same && !derivedToBase)
                                    result = -1;
                            }
                        }
                    }
                }
                // C++20 char8_t is a distinct pointer type: its UTF-8 literal exception above
                // must not make it a char* match, and opaque LLVM pointers erase that mismatch.
                const std::string cxxPointerArgumentType = !originalArgType.TypeName.empty()
                    ? ResolveTypeAlias(originalArgType.TypeName) : arg.InferSourceTypeName;
                if (candidate.IsCxx && originalArgType.Pointer && candidateParamItr->Pointer
                    && cxxPointerArgumentType == "c8"
                    && ResolveTypeAlias(candidateParamItr->TypeName) == "char")
                    result = -1;
                // A class pointer parameter bound as `void*` takes only that class or a class
                // derived from it; a proven unrelated class is not viable in C++.
                if (result >= 0 && candidate.IsCxx)
                {
                    std::string spelledBase;
                    bool bySpelling = false;
                    if (CxxVoidParamClassRelation(candidate,
                            (size_t)std::distance(candidate.Parameters.begin(), candidateParamItr),
                            *candidateParamItr, arg.TypeAndValue, spelledBase, bySpelling)
                        == CxxSpelledParamRelation::Unrelated)
                        result = -1;
                }
                if (candidate.IsCxx && IsCxxReferenceParameter(candidate, paramIndex)
                    && !userConversionForArgument
                    && (IsCxxNullTypedArgument(arg) || IsNullPointerConstantArgument(arg, true))
                    && !CxxReferenceAllowsNullPointerConversion(*candidateParamItr,
                        CxxReferenceParameterSpelling(candidate, paramIndex)))
                    result = -1;
                const bool functionDesignator = arg.TypeAndValue.IsFunctionPointer
                    || llvm::isa_and_nonnull<llvm::Function>(arg.Primary);
                if (candidate.IsCxx && candidateParamItr != candidate.Parameters.end()
                    && candidateParamItr->TypeName == "bool" && !candidateParamItr->Pointer
                    && !candidateParamItr->IsAlias && !candidateParamItr->IsRvalueRef
                    && functionDesignator)
                    result = 1;
                if (!stringLiteralFitsArrayReference(candidate, paramIndex, arg))
                    result = -1;
                // Native floating pair (double and long double lower alike): exact 0, float -> double a
                // promotion, any other floating widen a conversion - so {double, longdouble} picks like clang.
                if (integerCost < 0 && result >= 0 && !candidate.IsCxx && arg.BaseType != nullptr
                    && arg.BaseType->isFloatingPointTy()
                    && FloatingBitsOfName(ScalarArgumentReferent(*candidateParamItr).TypeName) != -1)
                {
                    const ScalarArgConversion floatConv = ClassifyScalarArgConversion(arg,
                        ScalarArgumentReferent(*candidateParamItr));
                    if (floatConv == ScalarArgConversion::Exact) integerCost = 0;
                    else if (floatConv == ScalarArgConversion::Widen)
                        integerCost = arg.BaseType->isFloatTy()
                            && ScalarArgumentReferent(*candidateParamItr).TypeName == "double"
                            ? 1 : kIntegerConversionCost;
                }
                integerCosts.push_back(integerCost);
                standardCosts.push_back(integerCost);
                pointerCosts.push_back(pointerCost);
                if (paramIndex < userConversionArguments.size())
                {
                    userConversionArguments[paramIndex] = userConversions > userConversionsBeforeArgument;
                    boolCoercionArguments[paramIndex] = boolCoercions > boolCoercionsBeforeArgument;
                }
                if (standardCosts.back() < 0
                    && IsNullPointerConstantArgument(arg, candidate.IsCxx)
                    && candidateParamItr->Pointer && !candidateParamItr->IsArrayView
                    && (!IsCxxReferenceParameter(candidate, paramIndex)
                        || CxxReferenceAllowsNullPointerConversion(*candidateParamItr,
                            CxxReferenceParameterSpelling(candidate, paramIndex))))
                    standardCosts.back() = kIntegerConversionCost;

                // Preserve the original enum array for C++ ranking after normal matching has
                // lowered it to a pointer, including the fixed-extent and element-cv checks.
                const bool hasEnumArraySource = fixedEnumArrayArgument
                    && (IsCxxFixedArrayArgument(arg)
                        || (arg.HasOriginalArgumentType
                            && CxxArrayReferenceSpelling(candidate, paramIndex)));
                if (candidate.IsCxx && candidateParamItr != candidate.Parameters.end()
                    && hasEnumArraySource)
                {
                    if (!enumArrayRanks)
                        enumArrayRanks = RankCxxConversionSequences(arguments, candidate);
                    if (paramIndex < enumArrayRanks->size())
                    {
                        result = (*enumArrayRanks)[paramIndex].cxxViable
                            ? (*enumArrayRanks)[paramIndex].rank : -1;
                    }
                }
                // Keep native variadic string-to-char* calls viable for their established diagnostic.
                const bool variadicStringToCharPointer = candidate.Variadic && !candidate.IsCxx
                    && !arg.TypeAndValue.Pointer
                    && (arg.TypeAndValue.TypeName == "string"
                        || (arg.Primary != nullptr
                            && arg.Primary->getType()
                                == llvm::StructType::getTypeByName(*context, "string")))
                    && candidateParamItr->Pointer
                    && (candidateParamItr->TypeName == "char" || candidateParamItr->TypeName == "i8");
                if (variadicStringToCharPointer && result < 0)
                    result = 1;
                if (result != 0)
                {
                    perfectMatch = false;
                }

                if (result < 0)
                {
                    promotionMatch = false;
                    implicitMatch = false;
                }

                if (!(perfectMatch || promotionMatch || implicitMatch))
                {
                    // quick break if matches is no longer possible.
                    break;
                }

                ++candidateParamItr;
            }

            const int omitted = candidate.Parameters.size() > arguments.size()
                ? (int)(candidate.Parameters.size() - arguments.size()) : 0;
            if (perfectMatch || promotionMatch || implicitMatch)
            {
                Ranked ranked;
                ranked.pair = &pair;
                // Enum-to-integer is a promotion in a joined native-template set and for a C++
                // candidate (even at the enum's fixed underlying type), never an exact match.
                const bool exactForRanking = perfectMatch && !constDiscardNotViable
                    && !((rankEnumToIntegerAsConversion || candidate.IsCxx) && enumToIntegerConversion)
                    && !(candidate.Variadic
                        && (!candidate.IsCxx || arguments.size() > candidate.Parameters.size()));
                ranked.perfectMatch = exactForRanking;
                ranked.enumToIntegerConversion = enumToIntegerConversion;
                ranked.shapeMismatches = shapeMismatches;
                ranked.boolCoercions = boolCoercions;
                ranked.constRefMaterializations = constRefMaterializations;
                ranked.mutableRefPreference = mutableRefPreference;
                ranked.omitted = omitted;
                ranked.constAddedConversions = constAddedConversions;
                ranked.refPtrConstMismatches = refPtrConstMismatches;
                ranked.cxxPointeeConstMismatches = cxxPointeeConstMismatches;
                ranked.callbackConstMismatches = callbackConstMismatches;
                ranked.callbackConstUnproven = callbackConstUnproven;
                ranked.cxxPointeeConstNotViable = cxxPointeeConstNotViable;
                ranked.cxxCallbackNotViable = cxxCallbackNotViable;
                ranked.unrelatedPointeeNotViable = unrelatedPointeeNotViable;
                ranked.constDiscardNotViable = constDiscardNotViable;
                ranked.normalizedCxxXvaluePointerNotViable = normalizedCxxXvaluePointerNotViable;
                ranked.defaultArgumentNotViable = defaultArgumentNotViable;
                ranked.userConversions = userConversions;
                ranked.userConversionCost = userConversionCost;
                ranked.userConversionNames = userConversionNames;
                ranked.moveScore = ScoreMoveAgreement(arguments, candidate);
                ranked.integerCosts = std::move(integerCosts);
                ranked.standardCosts = std::move(standardCosts);
                ranked.pointerCosts = std::move(pointerCosts);
                ranked.userConversionArguments = std::move(userConversionArguments);
                ranked.boolCoercionArguments = std::move(boolCoercionArguments);
                ranked.ellipsisArguments.resize(arguments.size(), false);
                if (!candidate.IsCxx && candidate.Variadic)
                    for (size_t i = candidate.Parameters.size(); i < arguments.size(); ++i)
                        ranked.ellipsisArguments[i] = true;
                ranked.nullPointerConversions = nullPointerConversions;
                (exactForRanking ? perfect : possible).push_back(std::move(ranked));
            }
        }

        // C++ viability: a const-dropping candidate leaves the set while any other is viable.
        auto cxxConstViable = [](const Ranked& r) { return !r.cxxPointeeConstNotViable; };
        if (std::any_of(perfect.begin(), perfect.end(), cxxConstViable)
            || std::any_of(possible.begin(), possible.end(), cxxConstViable))
        {
            std::erase_if(perfect, [](const Ranked& r) { return r.cxxPointeeConstNotViable; });
            std::erase_if(possible, [](const Ranked& r) { return r.cxxPointeeConstNotViable; });
        }
        // Generic templates never join a set with concrete overloads, so an all-unrelated set
        // keeps its legacy pick rather than failing the call.
        auto pointeeViable = [](const Ranked& r) { return !r.unrelatedPointeeNotViable; };
        if (std::any_of(perfect.begin(), perfect.end(), pointeeViable)
            || std::any_of(possible.begin(), possible.end(), pointeeViable))
        {
            std::erase_if(perfect, [](const Ranked& r) { return r.unrelatedPointeeNotViable; });
            std::erase_if(possible, [](const Ranked& r) { return r.unrelatedPointeeNotViable; });
        }
        auto constKeepingViable = [](const Ranked& r) { return !r.constDiscardNotViable; };
        if (std::any_of(perfect.begin(), perfect.end(), constKeepingViable)
            || std::any_of(possible.begin(), possible.end(), constKeepingViable))
        {
            std::erase_if(perfect, [](const Ranked& r) { return r.constDiscardNotViable; });
            std::erase_if(possible, [](const Ranked& r) { return r.constDiscardNotViable; });
        }
        auto normalizedXvaluePointerViable = [](const Ranked& r) {
            return !r.normalizedCxxXvaluePointerNotViable;
        };
        if (std::any_of(perfect.begin(), perfect.end(), normalizedXvaluePointerViable)
            || std::any_of(possible.begin(), possible.end(), normalizedXvaluePointerViable))
        {
            std::erase_if(perfect, [](const Ranked& r) { return r.normalizedCxxXvaluePointerNotViable; });
            std::erase_if(possible, [](const Ranked& r) { return r.normalizedCxxXvaluePointerNotViable; });
        }
        // T142: a `default` argument leaves every reference/sink overload while a by-value one is viable.
        auto defaultArgumentViable = [](const Ranked& r) { return !r.defaultArgumentNotViable; };
        if (std::any_of(perfect.begin(), perfect.end(), defaultArgumentViable)
            || std::any_of(possible.begin(), possible.end(), defaultArgumentViable))
        {
            std::erase_if(perfect, [](const Ranked& r) { return r.defaultArgumentNotViable; });
            std::erase_if(possible, [](const Ranked& r) { return r.defaultArgumentNotViable; });
        }

        using Result = std::pair<std::vector<NamedVariable>, FunctionSymbol>;

        // Keeps only the members of `set` whose key is lowest.
        auto keepLowest = [](std::vector<const Ranked*>& set, auto key) {
            int best = std::numeric_limits<int>::max();
            for (const Ranked* r : set)
                best = std::min(best, key(*r));
            std::erase_if(set, [&](const Ranked* r) { return key(*r) != best; });
        };

        // A candidate must be no worse at every judged pointer and integer position, then better at one.
        auto dominates = [hasNamedArguments](const Ranked& a, const Ranked& b) {
            bool strictlyBetter = false;
            auto isEllipsis = [](const Ranked& r, size_t i) {
                return i < r.ellipsisArguments.size() && r.ellipsisArguments[i];
            };
            const bool comparesEllipsis = !hasNamedArguments
                && (std::any_of(a.ellipsisArguments.begin(), a.ellipsisArguments.end(),
                [](bool ellipsis) { return ellipsis; })
                || std::any_of(b.ellipsisArguments.begin(), b.ellipsisArguments.end(),
                    [](bool ellipsis) { return ellipsis; }));
            const size_t argumentCount = std::max(a.ellipsisArguments.size(),
                                                  b.ellipsisArguments.size());
            for (size_t i = 0; i < argumentCount; ++i)
            {
                const bool aEllipsis = isEllipsis(a, i);
                const bool bEllipsis = isEllipsis(b, i);
                if (comparesEllipsis)
                {
                    if (aEllipsis && !bEllipsis)
                        return false;
                    if (bEllipsis && !aEllipsis)
                        strictlyBetter = true;
                    if (!aEllipsis && !bEllipsis)
                    {
                        const bool aUserConversion = i < a.userConversionArguments.size()
                            && a.userConversionArguments[i];
                        const bool aBoolCoercion = i < a.boolCoercionArguments.size()
                            && a.boolCoercionArguments[i];
                        if (aUserConversion || aBoolCoercion)
                        {
                            const bool bStandardKnown = i < b.standardCosts.size()
                                && b.standardCosts[i] >= 0;
                            const bool bIntegerKnown = i < b.integerCosts.size()
                                && b.integerCosts[i] >= 0;
                            const bool bPointerKnown = i < b.pointerCosts.size()
                                && b.pointerCosts[i] >= 0;
                            const bool betterThanBool = (bStandardKnown
                                    && b.standardCosts[i] < kIntegerConversionCost)
                                || (bIntegerKnown && b.integerCosts[i] < kIntegerConversionCost)
                                || (bPointerKnown && b.pointerCosts[i] == 0);
                            if ((aUserConversion && (bStandardKnown || bIntegerKnown || bPointerKnown))
                                || (aBoolCoercion && betterThanBool))
                                return false;
                        }
                    }
                }
            }
            auto compareCosts = [&](const std::vector<int>& aCosts, const std::vector<int>& bCosts) {
                const size_t count = std::min(aCosts.size(), bCosts.size());
                for (size_t i = 0; i < count; ++i)
                {
                    if (isEllipsis(a, i) || isEllipsis(b, i))
                        continue;
                    if (aCosts[i] < 0 || bCosts[i] < 0)
                        continue;
                    if (aCosts[i] > bCosts[i])
                        return false;
                    if (aCosts[i] < bCosts[i])
                        strictlyBetter = true;
                }
                return true;
            };
            if (!a.pair->second.IsCxx && !b.pair->second.IsCxx
                && !compareCosts(a.pointerCosts, b.pointerCosts))
                return false;
            if (!compareCosts(a.integerCosts, b.integerCosts))
                return false;
            return strictlyBetter;
        };
        auto pointerCostsCross = [](const Ranked& a, const Ranked& b) {
            if (a.pair->second.IsCxx || b.pair->second.IsCxx)
                return false;
            bool aBetter = false;
            bool bBetter = false;
            const size_t count = std::min(a.pointerCosts.size(), b.pointerCosts.size());
            for (size_t i = 0; i < count; ++i)
            {
                if (a.pointerCosts[i] < 0 || b.pointerCosts[i] < 0)
                    continue;
                aBetter |= a.pointerCosts[i] < b.pointerCosts[i];
                bBetter |= b.pointerCosts[i] < a.pointerCosts[i];
            }
            return aBetter && bBetter;
        };

        enum class TieKind { IdenticalParameters, RankedStandardOnly, InheritedBaseAmbiguity, Other };
        auto classifyTie = [&](const Ranked& a, const Ranked& b) {
            const auto& aParams = a.pair->second.Parameters;
            const auto& bParams = b.pair->second.Parameters;
            if (aParams.size() != bParams.size())
                return TieKind::Other;
            bool anyDiffers = false;
            for (size_t i = 0; i < aParams.size(); ++i)
            {
                if (aParams[i].IsMove == bParams[i].IsMove
                    && aParams[i].ToUniqueString(*this) == bParams[i].ToUniqueString(*this))
                    continue;
                anyDiffers = true;
                const bool integerJudged = i < a.integerCosts.size() && i < b.integerCosts.size()
                    && a.integerCosts[i] >= 0 && b.integerCosts[i] >= 0
                    && enumBackingTypes.count(aParams[i].TypeName) == 0
                    && enumBackingTypes.count(bParams[i].TypeName) == 0;
                const bool nullPointerRanked = i < a.integerCosts.size() && i < b.integerCosts.size()
                    && i < a.standardCosts.size() && i < b.standardCosts.size()
                    && a.integerCosts[i] < 0 && b.integerCosts[i] < 0
                    && a.standardCosts[i] >= 0 && b.standardCosts[i] >= 0;
                size_t sourceArgumentIndex = i;
                if (a.pair->second.IsMethod
                    && a.pair->second.Parameters.size() == a.pair->first.size() + 1
                    && i > 0 && !a.pair->second.Parameters.front().VariableName.empty())
                    sourceArgumentIndex = i - 1;
                const bool templateNullPointerTie = reportNullPointerTemplateAmbiguity
                    && sourceArgumentIndex < a.pair->first.size()
                    && (IsNullptrLiteralArgument(a.pair->first[sourceArgumentIndex])
                        || IsNullPointerConstantArgument(a.pair->first[sourceArgumentIndex], false))
                    && aParams[i].Pointer && bParams[i].Pointer
                    && !aParams[i].IsArrayView && !bParams[i].IsArrayView;
                const bool nullPointerJudged = nullPointerRanked || templateNullPointerTie;
                const bool judged = integerJudged || nullPointerJudged;
                if (!judged)
                    return TieKind::Other;
            }
            if (!anyDiffers)
            {
                if (a.pair->second.IsCxx && b.pair->second.IsCxx
                    && a.pair->second.IsMethod && b.pair->second.IsMethod
                    && !a.pair->second.CxxInheritedOwner.empty()
                    && !b.pair->second.CxxInheritedOwner.empty()
                    && a.pair->second.CxxInheritedOwner != b.pair->second.CxxInheritedOwner)
                    return TieKind::InheritedBaseAmbiguity;
                return (a.pair->second.IsCxx || b.pair->second.IsCxx) ? TieKind::Other
                                                                      : TieKind::IdenticalParameters;
            }
            return TieKind::RankedStandardOnly;
        };

        /*
         * Settles candidates every tie-break above left equal. Identical parameter lists: the later
         * registration shadows the earlier (a program's own `void WaitForExit(int)` over the
         * synthesized `bool WaitForExit(int)`). A tie that only integer identity or null-pointer
         * conversion ranking could have decided is a genuine ambiguity, reported through `tiedOut`.
         * A tie at any other kind of position is outside this ranking and keeps the legacy pick.
         */
        auto settle = [&](const std::vector<const Ranked*>& best, bool legacyLastWins) -> const Ranked* {
            if (best.size() == 1)
                return best.front();
            bool allIdentical = true;
            bool anyRankedOnly = false;
            bool anyInheritedBaseAmbiguity = false;
            bool anyOther = false;
            for (size_t i = 0; i < best.size(); ++i)
                for (size_t j = i + 1; j < best.size(); ++j)
                {
                    TieKind kind = classifyTie(*best[i], *best[j]);
                    allIdentical &= kind == TieKind::IdenticalParameters;
                    anyRankedOnly |= kind == TieKind::RankedStandardOnly;
                    anyInheritedBaseAmbiguity |= kind == TieKind::InheritedBaseAmbiguity;
                    anyOther |= kind == TieKind::Other;
                }
            if (allIdentical)
                return best.back();
            if (anyInheritedBaseAmbiguity && tiedOut != nullptr)
            {
                for (const Ranked* r : best)
                    tiedOut->push_back(r->pair->second);
                return nullptr;
            }
            if (anyRankedOnly && !anyOther && tiedOut != nullptr)
            {
                for (const Ranked* r : best)
                    tiedOut->push_back(r->pair->second);
                return nullptr;
            }
            return legacyLastWins ? best.back() : best.front();
        };

        /*
         * C++ [over.match.best] over an all-C++ candidate set, argument by argument: a candidate
         * no worse at every argument and better at one removes the other from BOTH tiers, and two
         * survivors each better at some argument are ambiguous. The tiers alone cannot see this:
         * they count conversions per candidate, and a floating position is never ranked in them.
         */
        // A floating binary-operator operand is ranked by the C++ sequences alone: a native operator
        // that is not viable for the call (CFlat's string `operator+`) must not keep it on the tiers.
        const bool floatRuleCall = !candidates.empty()
            && std::any_of(candidates.front().first.begin(), candidates.front().first.end(),
                           [](const NamedVariable& a) { return a.CxxOperatorFloatToInteger; });
        const bool cxxRanking = tiedOut != nullptr && !candidates.empty()
            && (std::all_of(candidates.begin(), candidates.end(), [](const auto& c) {
                   return c.second.IsCxx; })
                || (floatRuleCall && std::all_of(perfect.begin(), perfect.end(), [](const Ranked& r) {
                       return r.pair->second.IsCxx; })
                    && std::all_of(possible.begin(), possible.end(), [](const Ranked& r) {
                       return r.pair->second.IsCxx; })
                    && !(perfect.empty() && possible.empty())));
        std::map<const Result*, std::vector<CxxConversionRank>> cxxRanks;
        std::set<const Result*> receiverCvRejected;
        // A variadic whose ellipsis receives an argument joins the ranking: its declared
        // parameters rank as usual, every argument past them is an ellipsis conversion.
        std::vector<Ranked> ellipsisRanked;
        ellipsisRanked.reserve(cxxEllipsisCandidates.size());
        for (const Result* pair : cxxEllipsisCandidates)
            ellipsisRanked.push_back(Ranked{ .pair = pair });
        const Ranked* ellipsisWinner = ellipsisRanked.empty() ? nullptr : &ellipsisRanked.back();
        auto fullyRanked = [](const std::vector<CxxConversionRank>& ranks) {
            return std::none_of(ranks.begin(), ranks.end(),
                                [](const CxxConversionRank& r) {
                                    return r.rank == -1 || r.rank == kCxxNonViableRank;
                                });
        };
        if (cxxRanking)
        {
            std::vector<const Ranked*> viable;
            viable.reserve(viable.size() + perfect.size());
            for (const Ranked& r : perfect) viable.push_back(&r);
            for (const Ranked& r : possible) viable.push_back(&r);
            for (const Ranked& r : ellipsisRanked) viable.push_back(&r);
            for (const Ranked* r : viable)
            {
                auto ranks = RankCxxConversionSequences(r->pair->first, r->pair->second,
                                                        candidates.size() > 1);
                if (r->pair->second.Variadic)
                    for (size_t i = r->pair->second.Parameters.size(); i < ranks.size(); ++i)
                    {
                        ranks[i].rank = kCxxEllipsisRank;
                        ranks[i].cxxViable = true;
                    }
                if (!ranks.empty() && ranks.front().implicitObjectCvNonViable)
                    receiverCvRejected.insert(r->pair);
                cxxRanks[r->pair] = std::move(ranks);
            }
            {
                std::vector<std::vector<CxxConversionRank>*> rankedCandidates;
                for (auto& [pair, ranks] : cxxRanks) rankedCandidates.push_back(&ranks);
                PreferCxxDeepPointerExact(rankedCandidates);
            }
            if (!receiverCvRejected.empty())
            {
                std::erase_if(viable, [&](const Ranked* r) {
                    return receiverCvRejected.count(r->pair) != 0;
                });
                if (viable.empty()) return Result{};
            }
            // [over.match.best] 2.4: on equal conversion sequences a non-template beats a function
            // template specialization (a deduction wrapper or a demangled `name<...>`).
            auto isTemplateCandidate = [&](const FunctionSymbol& f) {
                return f.UniqueName.starts_with("__cflat_tpl_") || IsCxxTemplateSpecializationSymbol(f);
            };
            std::set<const Result*> dominated;
            auto hasKnownNonViableArgument = [&](const Ranked* r) {
                const auto rankIt = cxxRanks.find(r->pair);
                return rankIt != cxxRanks.end()
                    && std::any_of(rankIt->second.begin(), rankIt->second.end(),
                        [](const CxxConversionRank& rank) {
                            return rank.rank == kCxxNonViableRank
                                || rank.implicitObjectCvNonViable;
                        });
            };
            auto hasNonViableArrayReferenceBinding = [&](const Ranked* r) {
                const auto rankIt = cxxRanks.find(r->pair);
                return rankIt != cxxRanks.end()
                    && std::any_of(rankIt->second.begin(), rankIt->second.end(),
                        [](const CxxConversionRank& rank) {
                            return rank.arrayReferenceBinding && !rank.cxxViable;
                        });
            };
            if (!viable.empty() && std::all_of(viable.begin(), viable.end(),
                                                hasNonViableArrayReferenceBinding))
                return Result{};
            // A mixed set (`ip(const E (&)[2])` + `ip(int)` for `E[3]`): every candidate proven
            // non-viable and one of them an array reference, so clang refuses too.
            if (!viable.empty() && std::all_of(viable.begin(), viable.end(), hasKnownNonViableArgument)
                && std::any_of(viable.begin(), viable.end(), hasNonViableArrayReferenceBinding))
                return Result{};
            // A C++ candidate with one proven non-viable argument is not in the viable set. Keep
            // the legacy fallback only when every admitted candidate is proven non-viable.
            if (std::any_of(viable.begin(), viable.end(), [&](const Ranked* r) {
                    return !hasKnownNonViableArgument(r);
                }))
                for (const Ranked* r : viable)
                    if (hasKnownNonViableArgument(r)) dominated.insert(r->pair);
            // A function value this model cannot judge against such a parameter is refused beside a
            // viable non-function rival (bool): picking it could call through a type C++ forbids.
            {
                std::vector<const Ranked*> live;
                bool unproven = false;
                bool otherShape = false;
                bool exact = false;     // a candidate whose clang spelling equals the value's settles it
                for (const Ranked* r : viable)
                    if (dominated.count(r->pair) == 0)
                    {
                        live.push_back(r);
                        const auto& candidateRanks = cxxRanks[r->pair];
                        const bool flagged = std::any_of(candidateRanks.begin(), candidateRanks.end(),
                            [](const CxxConversionRank& rank) { return rank.functionValueUnproven; });
                        unproven |= flagged;
                        otherShape |= std::none_of(candidateRanks.begin(), candidateRanks.end(),
                            [](const CxxConversionRank& rank) { return rank.functionValueUnranked; });
                        exact |= std::any_of(candidateRanks.begin(), candidateRanks.end(),
                            [](const CxxConversionRank& rank) { return rank.functionValueExact; });
                    }
                if (unproven && otherShape && !exact)
                {
                    for (const Ranked* r : live)
                        tiedOut->push_back(r->pair->second);
                    return Result{};
                }
            }
            for (const Ranked* a : viable)
                for (const Ranked* b : viable)
                {
                    bool crossing = false;
                    if (a == b || dominated.count(a->pair) != 0
                        || dominated.count(b->pair) != 0) continue;
                    const int order = CompareCxxConversionRanks(cxxRanks[a->pair], cxxRanks[b->pair],
                                                                crossing);
                    if (order == -1
                        || (order == 0 && !crossing && isTemplateCandidate(b->pair->second)
                            && !isTemplateCandidate(a->pair->second)))
                        dominated.insert(b->pair);
                }
            std::vector<const Ranked*> survivors;
            for (const Ranked* r : viable)
                if (dominated.count(r->pair) == 0)
                    survivors.push_back(r);
            bool anyCrossing = false;
            for (size_t i = 0; i < survivors.size(); ++i)
                for (size_t j = i + 1; j < survivors.size(); ++j)
                {
                    bool crossing = false;
                    CompareCxxConversionRanks(cxxRanks[survivors[i]->pair],
                                              cxxRanks[survivors[j]->pair], crossing);
                    anyCrossing |= crossing;
                }
            // Refuse only when every survivor is fully judged: an unjudged one might beat both.
            if (anyCrossing && std::all_of(survivors.begin(), survivors.end(), [&](const Ranked* r) {
                    return fullyRanked(cxxRanks[r->pair]); }))
            {
                for (const Ranked* r : survivors)
                    tiedOut->push_back(r->pair->second);
                return Result{};
            }
            /*
             * Survivors no argument tells apart: C++ finds no best viable function. Refused only
             * for fully judged, distinct, non-template declarations (the template tie-breakers
             * and a second registration of one declaration are not ranked here). A by-value vs
             * reference pair stays with the tiers below (ruling: by-value beats a const T& temp).
             */
            auto referenceMix = [](const FunctionSymbol& x, const FunctionSymbol& y) {
                for (size_t k = 0; k < x.Parameters.size() && k < y.Parameters.size(); ++k)
                    if ((x.Parameters[k].IsAlias || x.Parameters[k].IsRvalueRef)
                        != (y.Parameters[k].IsAlias || y.Parameters[k].IsRvalueRef))
                        return true;
                return false;
            };
            auto isTemplateSpecialization = [&](const FunctionSymbol& symbol) {
                return symbol.IsCxxTemplateSpecialization
                    || symbol.UniqueName.starts_with("__cflat_tpl_")
                    || IsCxxTemplateSpecializationSymbol(symbol);
            };
            std::set<std::string> declarations;
            // A by-value and a `Base&&` derived-to-base binding to two UNRELATED bases: 4.4 orders
            // only bases on one chain, so the pair ties (clang: ambiguous). Judged per mixed parameter.
            auto unrelatedDerivedMix = [](const std::vector<CxxConversionRank>& rx,
                                          const std::vector<CxxConversionRank>& ry,
                                          const FunctionSymbol& x, const FunctionSymbol& y) {
                for (size_t k = 0; k < rx.size() && k < ry.size() && k < x.Parameters.size()
                                    && k < y.Parameters.size(); ++k)
                {
                    const bool mixed = (x.Parameters[k].IsAlias || x.Parameters[k].IsRvalueRef)
                        != (y.Parameters[k].IsAlias || y.Parameters[k].IsRvalueRef);
                    const bool unrelated = rx[k].rank == 2 && ry[k].rank == 2
                        && rx[k].from == ry[k].from && !rx[k].toClass.empty() && !ry[k].toClass.empty()
                        && rx[k].toClass != ry[k].toClass;
                    if (mixed && !unrelated) return false;
                }
                return true;
            };
            // Equal-rank class reference/value bindings and distinct scalar rvalue-ref/value conversions tie.
            // User-defined sequences through different conversions still use the tiers below.
            auto sameClassIdentityMix = [this](const std::vector<CxxConversionRank>& rx,
                                               const std::vector<CxxConversionRank>& ry,
                                               const FunctionSymbol& x, const FunctionSymbol& y) {
                for (size_t k = 0; k < rx.size() && k < ry.size() && k < x.Parameters.size()
                                    && k < y.Parameters.size(); ++k)
                {
                    const bool mixed = (x.Parameters[k].IsAlias || x.Parameters[k].IsRvalueRef)
                        != (y.Parameters[k].IsAlias || y.Parameters[k].IsRvalueRef);
                    if (!mixed) continue;
                    if (!IsCxxRecord(x.Parameters[k].TypeName)
                        || x.Parameters[k].TypeName != y.Parameters[k].TypeName
                        || rx[k].rank != ry[k].rank)
                        return false;
                    // [over.ics.rank] 3.3: the same conversion function (or converting ctor, empty
                    // userFunction) and the same second standard conversion are indistinguishable.
                    if (rx[k].rank == 3)
                    {
                        if (rx[k].userFunction != ry[k].userFunction || rx[k].second != ry[k].second
                            || !rx[k].ambiguousOperators.empty() || !ry[k].ambiguousOperators.empty())
                            return false;
                        continue;
                    }
                    const bool identity = rx[k].rank == 0;
                    const bool sameBase = CxxSameBaseBindRank(rx[k], ry[k], x.Parameters[k].TypeName);
                    if (!identity && !sameBase) return false;
                }
                return true;
            };
            auto sameScalarConversionReferenceMix = [this](const std::vector<CxxConversionRank>& rx,
                                                            const std::vector<CxxConversionRank>& ry,
                                                            const FunctionSymbol& x,
                                                            const FunctionSymbol& y) {
                bool sawRvalueRefMix = false;
                for (size_t k = 0; k < rx.size() && k < ry.size() && k < x.Parameters.size()
                                    && k < y.Parameters.size(); ++k)
                {
                    const auto& xp = x.Parameters[k];
                    const auto& yp = y.Parameters[k];
                    const bool xReference = xp.IsAlias || xp.IsRvalueRef;
                    const bool yReference = yp.IsAlias || yp.IsRvalueRef;
                    if (xReference == yReference) continue;
                    if (!(xp.IsRvalueRef && !yp.IsAlias && !yp.IsRvalueRef)
                        && !(yp.IsRvalueRef && !xp.IsAlias && !xp.IsRvalueRef))
                        return false;
                    sawRvalueRefMix = true;
                    const TypeAndValue xTarget = ScalarArgumentReferent(xp);
                    const TypeAndValue yTarget = ScalarArgumentReferent(yp);
                    if (xTarget.IsInteger() == -1 || yTarget.IsInteger() == -1
                        || rx[k].rank != 2 || ry[k].rank != 2
                        || rx[k].from.empty() || rx[k].from != ry[k].from
                        || !rx[k].toClass.empty() || !ry[k].toClass.empty()
                        || !rx[k].userFunction.empty() || !ry[k].userFunction.empty()
                        || !rx[k].ambiguousOperators.empty() || !ry[k].ambiguousOperators.empty())
                        return false;
                    const std::string xType = CxxIntegerParameterIdentity(x, k, xTarget);
                    const std::string yType = CxxIntegerParameterIdentity(y, k, yTarget);
                    if (xType.empty() || yType.empty() || xType == yType) return false;
                }
                return sawRvalueRefMix;
            };
            // CXXCALL4: a by-value scalar and a `const T&` reached through the SAME conversion function
            // and second standard conversion tie too ([over.ics.rank] 3.3), as for a class above.
            auto sameScalarConversionFunctionMix = [this](const std::vector<CxxConversionRank>& rx,
                                                          const std::vector<CxxConversionRank>& ry,
                                                          const FunctionSymbol& x, const FunctionSymbol& y) {
                bool sawMix = false;
                for (size_t k = 0; k < rx.size() && k < ry.size() && k < x.Parameters.size()
                                    && k < y.Parameters.size(); ++k)
                {
                    const auto& xp = x.Parameters[k];
                    const auto& yp = y.Parameters[k];
                    if ((xp.IsAlias || xp.IsRvalueRef) == (yp.IsAlias || yp.IsRvalueRef)) continue;
                    const auto& reference = xp.IsAlias || xp.IsRvalueRef ? xp : yp;
                    if (reference.IsRvalueRef || !reference.IsAlias || IsCxxRecord(xp.TypeName)
                        || CanonicalPrimitiveTypeName(ResolveTypeAlias(ScalarArgumentReferent(xp).TypeName))
                            != CanonicalPrimitiveTypeName(ResolveTypeAlias(ScalarArgumentReferent(yp).TypeName))
                        || rx[k].rank != 3 || ry[k].rank != 3 || rx[k].userFunction.empty()
                        || rx[k].userFunction != ry[k].userFunction || rx[k].second != ry[k].second
                        || !rx[k].ambiguousOperators.empty() || !ry[k].ambiguousOperators.empty())
                        return false;
                    sawMix = true;
                }
                return sawMix;
            };
            // CXXCALL6: a by-value scalar T and a non-const `T&` bound to a T lvalue are both identity
            // conversions ([over.ics.rank] 3.2.6 orders only two references): clang ties them.
            auto scalarValueMutableReferenceMix = [this](const std::vector<CxxConversionRank>& rx,
                                                         const std::vector<CxxConversionRank>& ry,
                                                         const FunctionSymbol& x, const FunctionSymbol& y) {
                bool sawMix = false;
                for (size_t k = 0; k < rx.size() && k < ry.size() && k < x.Parameters.size()
                                    && k < y.Parameters.size(); ++k)
                {
                    const auto& xp = x.Parameters[k];
                    const auto& yp = y.Parameters[k];
                    if ((xp.IsAlias || xp.IsRvalueRef) == (yp.IsAlias || yp.IsRvalueRef)) continue;
                    const bool xReference = xp.IsAlias || xp.IsRvalueRef;
                    const auto& reference = xReference ? xp : yp;
                    const auto& value = xReference ? yp : xp;
                    const auto& referenceRank = xReference ? rx[k] : ry[k];
                    if (reference.IsRvalueRef || !reference.IsAlias || reference.CxxConstRef()
                        || value.Pointer || IsCxxRecord(value.TypeName) || !value.IsPrimitive()
                        || rx[k].rank != 0 || ry[k].rank != 0 || referenceRank.refBind != 0
                        || referenceRank.cvBase.empty() || (referenceRank.cv & 1) != 0
                        || rx[k].from != ry[k].from
                        || CanonicalPrimitiveTypeName(ResolveTypeAlias(ScalarArgumentReferent(reference).TypeName))
                            != CanonicalPrimitiveTypeName(ResolveTypeAlias(value.TypeName)))
                        return false;
                    sawMix = true;
                }
                return sawMix;
            };
            bool indistinguishable = !anyCrossing && survivors.size() > 1;
            auto differentClassConstructorConversions = [this](
                    const std::vector<CxxConversionRank>& rx,
                    const std::vector<CxxConversionRank>& ry,
                    const FunctionSymbol& x, const FunctionSymbol& y) {
                for (size_t k = 0; k < rx.size() && k < ry.size()
                                    && k < x.Parameters.size() && k < y.Parameters.size(); ++k)
                    if (rx[k].rank == 3 && ry[k].rank == 3
                        && x.Parameters[k].TypeName != y.Parameters[k].TypeName
                        && IsCxxRecord(x.Parameters[k].TypeName)
                        && IsCxxRecord(y.Parameters[k].TypeName))
                    {
                        if (!rx[k].userFunction.empty() || !ry[k].userFunction.empty())
                            return rx[k].userFunction != ry[k].userFunction;
                        return true;
                    }
                return false;
            };
            for (size_t i = 0; indistinguishable && i < survivors.size(); ++i)
            {
                const std::string declared = CxxDeclarationLinkageName(survivors[i]->pair->second.UniqueName);
                indistinguishable = fullyRanked(cxxRanks[survivors[i]->pair])
                    && declarations.insert(declared).second
                    && !isTemplateSpecialization(survivors[i]->pair->second);
                for (size_t j = i + 1; indistinguishable && j < survivors.size(); ++j)
                {
                    bool crossing = false;
                    indistinguishable = CompareCxxConversionRanks(cxxRanks[survivors[i]->pair],
                                                                  cxxRanks[survivors[j]->pair], crossing) == 0
                        && (!referenceMix(survivors[i]->pair->second, survivors[j]->pair->second)
                            || differentClassConstructorConversions(
                                cxxRanks[survivors[i]->pair], cxxRanks[survivors[j]->pair],
                                survivors[i]->pair->second, survivors[j]->pair->second)
                            || CxxPointerReferenceValueMix(
                                survivors[i]->pair->first, survivors[i]->pair->second,
                                survivors[j]->pair->second)
                            || CxxLiteralArrayReferenceMix(survivors[i]->pair->first,
                                survivors[i]->pair->second, survivors[j]->pair->second,
                                survivors[i]->pair->second.IsMethod
                                    && survivors[i]->pair->second.Parameters.size()
                                        == survivors[i]->pair->first.size() + 1 ? 1 : 0)
                            || unrelatedDerivedMix(cxxRanks[survivors[i]->pair],
                                                   cxxRanks[survivors[j]->pair],
                                                   survivors[i]->pair->second,
                                                   survivors[j]->pair->second)
                            || sameClassIdentityMix(cxxRanks[survivors[i]->pair],
                                                    cxxRanks[survivors[j]->pair],
                                                    survivors[i]->pair->second,
                                                    survivors[j]->pair->second)
                            || sameScalarConversionReferenceMix(
                                cxxRanks[survivors[i]->pair], cxxRanks[survivors[j]->pair],
                                survivors[i]->pair->second, survivors[j]->pair->second)
                            || sameScalarConversionFunctionMix(
                                cxxRanks[survivors[i]->pair], cxxRanks[survivors[j]->pair],
                                survivors[i]->pair->second, survivors[j]->pair->second)
                            || scalarValueMutableReferenceMix(
                                cxxRanks[survivors[i]->pair], cxxRanks[survivors[j]->pair],
                                survivors[i]->pair->second, survivors[j]->pair->second));
                }
            }
            if (indistinguishable)
            {
                for (const Ranked* r : survivors)
                    tiedOut->push_back(r->pair->second);
                return Result{};
            }
            if (!survivors.empty())
            {
                std::erase_if(perfect, [&](const Ranked& r) { return dominated.count(r.pair) != 0; });
                std::erase_if(possible, [&](const Ranked& r) { return dominated.count(r.pair) != 0; });
                // The undominated ellipsis candidate declared last stands in as the fallback.
                ellipsisWinner = nullptr;
                for (const Ranked& r : ellipsisRanked)
                    if (dominated.count(r.pair) == 0)
                        ellipsisWinner = &r;
            }
        }

        if (!receiverCvRejected.empty())
        {
            std::erase_if(perfect, [&](const Ranked& r) {
                return receiverCvRejected.count(r.pair) != 0;
            });
            std::erase_if(possible, [&](const Ranked& r) {
                return receiverCvRejected.count(r.pair) != 0;
            });
            std::erase_if(ellipsisRanked, [&](const Ranked& r) {
                return receiverCvRejected.count(r.pair) != 0;
            });
            ellipsisWinner = ellipsisRanked.empty() ? nullptr : &ellipsisRanked.back();
        }

        /*
         * A candidate CFlat's call rules refuse (a narrowing or an int <-> floating argument, an
         * ambiguous conversion operator) is still viable in C++. The pick stands only if it beats
         * every such candidate; otherwise C++ would have refused the call or picked the other.
         */
        // Does CFlat's own scoring bind argument `i` of `pair` alone? Probed on a one-parameter
        // copy, without `tiedOut`, so the C++ ranking above does not recurse.
        auto cflatAccepts = [&](const Result& pair, size_t i) {
            // CVAMB r1: a by-value class parameter reached only through a conversion operator is bound
            // by clang's copy-initialization (the rank route); CFlat's one-parameter probe cannot see it.
            {
                const TypeAndValue& want = pair.second.Parameters[i];
                const TypeAndValue& have = pair.first[i].TypeAndValue;
                if (pair.second.IsCxx && IsCxxRecord(want.TypeName) && !want.Pointer && !want.ElemPointer
                    && !want.IsAlias && !want.IsRvalueRef && !have.Pointer && IsCxxRecord(have.TypeName)
                    && have.TypeName != want.TypeName && HasImplicitClassConversionOperator(have.TypeName)
                    && CxxClassConversionTies(have.TypeName, want.TypeName,
                                              have.IsConstObject() || have.CxxConstRef()).empty())
                {
                    std::string wrapperName;
                    std::string wrapperError;
                    if (RequestCxxVariadicConstructor(want.TypeName, { pair.first[i] }, wrapperName,
                                                      wrapperError, /*copyInit*/ true))
                        return true;
                }
            }
            FunctionSymbol probe = pair.second;
            probe.Parameters = { pair.second.Parameters[i] };
            probe.IsMethod = false;
            probe.UniqueName = "__cflat_udc_rank_probe";   // no declared C++ spelling to look up
            probe.CxxAbi.valid = false;
            probe.Recipe.paramSlots.clear();
            const std::vector<Result> one = { Result{ { pair.first[i] }, probe } };
            return !ComputeOverloadFunction(one).second.Parameters.empty();
        };
        auto finish = [&](const Ranked* winner) -> Result {
            // Only callback mismatches are refused here; a kept record-const drop keeps master's pick.
            if (winner == nullptr || winner->cxxCallbackNotViable)
                return Result{};
            if (selectedPerfectOut != nullptr)
                *selectedPerfectOut = winner->perfectMatch && !winner->enumToIntegerConversion;
            if (!cxxRanking || !fullyRanked(cxxRanks[winner->pair]))
                return *winner->pair;
            // CXXCALL6: a failed default wrapper ranked only through the new `T&` identity rule keeps
            // its pick, as when that argument was unjudged: RejectFailedCxxDefaultCandidate explains it.
            if (const auto request = cxxDefaultWrapperRequests_.find(winner->pair->second.UniqueName);
                request != cxxDefaultWrapperRequests_.end() && request->second.result < 0
                && std::any_of(cxxRanks[winner->pair].begin(), cxxRanks[winner->pair].end(),
                               [](const CxxConversionRank& r) { return r.scalarLvalueIdentity; }))
                return *winner->pair;
            const auto& won = cxxRanks[winner->pair];
            // CVAMB r2: every candidate is compared before a pick or a tie is decided ([over.match.best]).
            std::vector<std::pair<const Result*, std::vector<CxxConversionRank>>> strictlyPreferred;
            std::vector<std::pair<const Result*, std::vector<CxxConversionRank>>> incomparable;
            const Result* crossingRival = nullptr;
            const Result* firstTie = nullptr;
            for (const auto& pair : candidates)
            {
                const auto defaultRequest = cxxDefaultWrapperRequests_.find(pair.second.UniqueName);
                const bool failedDefault = defaultRequest != cxxDefaultWrapperRequests_.end()
                    && defaultRequest->second.result < 0;
                if ((!failedDefault && cxxRanks.count(&pair) != 0)
                    || !receiverRefQualifierMatches(pair.second, pair.first))
                    continue;
                // A deduction wrapper made for other argument identities is another
                // specialization C++ never considers for this call (long vs unsigned long).
                if (CxxDeductionWrapperDeducesOtherForCall(pair.second, pair.first))
                    continue;
                // A failed default remains viable even when CFlat's fallback ranks a rival first.
                // Its full declaration and its exact-arity wrapper are the same candidate.
                if (pair.second.UniqueName == winner->pair->second.UniqueName
                    || (failedDefault && CxxDeclarationLinkageName(pair.second.UniqueName)
                        == CxxDeclarationLinkageName(winner->pair->second.UniqueName)))
                    continue;
                const auto ranks = RankCxxConversionSequences(pair.first, pair.second,
                                                              candidates.size() > 1);
                // A ranked by-value class parameter is viable even though cxxViable only proves
                // const-reference bindings for candidates CFlat could not itself match.
                if (failedDefault && cxxRanks.count(&pair) != 0 ? !fullyRanked(ranks)
                    : !std::all_of(ranks.begin(), ranks.end(),
                                  [](const CxxConversionRank& r) { return r.cxxViable; }))
                    continue;
                bool crossing = false;
                // A winner kept only because no tier member was C++-viable (it drops a record
                // pointee const) loses to any candidate C++ can call.
                const int order = winner->cxxPointeeConstNotViable
                    ? 1 : CompareCxxConversionRanks(won, ranks, crossing);
                // CVTIE: a crossing reports order 0; each argument still ranks across, so it is incomparable.
                if (order == 2 || crossing)
                    incomparable.emplace_back(&pair, ranks);
                if (crossing && crossingRival == nullptr)
                    crossingRival = &pair;
                if (order == -1 || order == 2)
                    continue;
                if (failedDefault && order == 0 && !crossing
                    && IsCxxTemplateSpecializationSymbol(pair.second)
                    && !IsCxxTemplateSpecializationSymbol(winner->pair->second))
                    continue;
                // Strictly better in C++: report it by name at the first argument CFlat refuses.
                if (order == 1 && preferredOut != nullptr)
                    for (size_t i = 0; i < ranks.size(); ++i)
                    {
                        if (ranks[i].rank < 0 || cflatAccepts(pair, i))
                            continue;
                        const auto& param = pair.second.Parameters[i];
                        preferredOut->set = true;
                        preferredOut->preferred = pair.second;
                        preferredOut->picked = winner->pair->second;
                        preferredOut->argument = pair.second.IsMethod ? i : i + 1;
                        preferredOut->from = ranks[i].from;
                        preferredOut->to = SpellType(*this, param);
                        if (preferredOut->to.empty())
                            preferredOut->to = param.TypeName;
                        return Result{};
                    }
                // CVAMB r1: C++ strictly prefers this candidate and CFlat binds each of its arguments.
                if (order == 1 && preferredOut != nullptr)
                {
                    strictlyPreferred.emplace_back(&pair, ranks);
                    continue;
                }
                if (firstTie == nullptr)
                    firstTie = &pair;
            }
            for (const auto& [preferred, preferredRanks] : strictlyPreferred)
            {
                bool beatsRest = true;
                for (const auto& [other, otherRanks] : strictlyPreferred)
                {
                    bool crossing = false;
                    if (other != preferred && CompareCxxConversionRanks(preferredRanks, otherRanks, crossing) != -1)
                        beatsRest = false;
                }
                for (const auto& [incomparableResult, otherRanks] : incomparable)
                {
                    (void)incomparableResult;
                    bool crossing = false;
                    if (CompareCxxConversionRanks(preferredRanks, otherRanks, crossing) != -1)
                        beatsRest = false;
                }
                if (beatsRest)
                    return *preferred;
            }
            if (!strictlyPreferred.empty())
            {
                // CVTIE: one preferred candidate that does not beat an incomparable one ties with it.
                tiedOut->push_back(strictlyPreferred[0].first->second);
                tiedOut->push_back(strictlyPreferred.size() > 1 ? strictlyPreferred[1].first->second
                                                                : incomparable.front().first->second);
                return Result{};
            }
            // CVTIE: the pick does not beat a viable candidate each argument ranks across: no best one.
            if (crossingRival != nullptr && firstTie == nullptr && tiedOut != nullptr)
            {
                tiedOut->push_back(winner->pair->second);
                tiedOut->push_back(crossingRival->second);
                return Result{};
            }
            if (firstTie != nullptr)
            {
                tiedOut->push_back(winner->pair->second);
                tiedOut->push_back(firstTie->second);
                return Result{};
            }
            return *winner->pair;
        };

        /*
         * C++ overloads that differ ONLY in a callback parameter's pointee const
         * (`int(*)(const void*)` vs `int(*)(void*)`) are one CFlat signature and tie through every
         * filter above. Only among such a family, prefer the spelling matching the argument's.
         * The mapped signature keeps only the INNERMOST pointee const of a single-level pointer;
         * a callback returning a pointer, or any deeper pointer, could hide a const difference,
         * so equality is unprovable there and the preference declines; it also declines when an
         * argument reaching a callback parameter has no usable signature.
         */
        auto preferCallbackConstSpelling = [&](std::vector<const Ranked*>& best) {
            if (best.size() < 2) return;
            auto sameComponent = [](const TypeAndValue& a, const TypeAndValue& b) {
                return a.TypeName == b.TypeName && a.Pointer == b.Pointer
                    && a.ElemPointer == b.ElemPointer && a.ValuePointerDepth() == b.ValuePointerDepth()
                    && a.IsAlias == b.IsAlias && a.IsRvalueRef == b.IsRvalueRef
                    && a.CxxConstRef() == b.CxxConstRef() && a.PointeeConstBit() == b.PointeeConstBit()
                    && a.IsFunctionPointer == b.IsFunctionPointer;
            };
            auto lossless = [](const TypeAndValue& t) { return t.ValuePointerDepth() <= 1; };
            auto sameModuloCallbackConst = [&](const FunctionSymbol& a, const FunctionSymbol& b) {
                if (!a.IsCxx || !b.IsCxx || a.IsMethod != b.IsMethod
                    || a.CxxVolatile != b.CxxVolatile || !sameComponent(a.ReturnType, b.ReturnType)
                    || !lossless(a.ReturnType) || a.Parameters.size() != b.Parameters.size())
                    return false;
                bool differs = false;
                for (size_t i = 0; i < a.Parameters.size(); ++i)
                {
                    const TypeAndValue& p = a.Parameters[i];
                    const TypeAndValue& q = b.Parameters[i];
                    if (!sameComponent(p, q)) return false;
                    if (!p.IsFunctionPointer)
                    {
                        if (!lossless(p)) return false;
                        continue;
                    }
                    if (p.FuncPtrReturnPointer || q.FuncPtrReturnPointer
                        || p.FuncPtrReturnTypeName != q.FuncPtrReturnTypeName
                        || p.FuncPtrReturnPointer != q.FuncPtrReturnPointer
                        || p.FuncPtrReturnPointerDepth != q.FuncPtrReturnPointerDepth
                        || p.FuncPtrParams.size() != q.FuncPtrParams.size())
                        return false;
                    for (size_t k = 0; k < p.FuncPtrParams.size(); ++k)
                    {
                        const auto& x = p.FuncPtrParams[k];
                        const auto& y = q.FuncPtrParams[k];
                        if (x.TypeName != y.TypeName || x.Pointer != y.Pointer
                            || x.PointerDepth != y.PointerDepth || x.IsRvalueRef != y.IsRvalueRef
                            || x.PointerDepth > 1)
                            return false;
                        differs = differs || x.IsPointeeConst != y.IsPointeeConst;
                    }
                }
                return differs;
            };
            for (size_t i = 1; i < best.size(); ++i)
                if (!sameModuloCallbackConst(best[0]->pair->second, best[i]->pair->second))
                    return;
            for (const Ranked* r : best)
                if (r->callbackConstUnproven) return;
            keepLowest(best, [](const Ranked& r) { return r.callbackConstMismatches; });
        };

        // RULING, every candidate shape: at the same rank a by-value bind beats a C++ `const T&` scalar
        // temporary. Counted from the candidate's own parameters (a method's integer identity names the
        // referent, so the arm count never sees it); a leading implicit `this` is skipped, as classifyTie does.
        auto keepFewestConstRefTemporaries = [&](std::vector<const Ranked*>& best) {
            keepLowest(best, [&](const Ranked& r) {
                // The rank flag is set only where the conversion rank is above identity, so an identity
                // bind (`gi(i)` with `const int&` and `int`) is never a temporary.
                int count = 0;
                auto found = cxxRanks.find(r.pair);
                if (found == cxxRanks.end())
                {
                    auto ranks = RankCxxConversionSequences(r.pair->first, r.pair->second,
                                                             candidates.size() > 1);
                    found = cxxRanks.emplace(r.pair, std::move(ranks)).first;
                }
                for (const CxxConversionRank& rank : found->second)
                    count += rank.constRefTemporary ? 1 : 0;
                return count;
            });
        };
        auto preferCxxDefaultWrapperForSameDeclaration = [&](std::vector<const Ranked*>& best) {
            if (!cxxRanking)
            {
                keepLowest(best, [](const Ranked& r) { return r.omitted; });
                return;
            }
            auto declarationName = [](const std::string& name) { return CxxDeclarationLinkageName(name); };
            std::map<std::string, int> minimumOmitted;
            for (const Ranked* ranked : best)
            {
                const std::string name = declarationName(ranked->pair->second.UniqueName);
                auto [found, inserted] = minimumOmitted.try_emplace(name, ranked->omitted);
                if (!inserted) found->second = std::min(found->second, ranked->omitted);
            }
            std::erase_if(best, [&](const Ranked* ranked) {
                const auto& name = declarationName(ranked->pair->second.UniqueName);
                return ranked->omitted != minimumOmitted[name];
            });
        };

        if (!perfect.empty())
        {
            std::vector<const Ranked*> best;
            best.reserve(best.size() + perfect.size());
            for (const Ranked& r : perfect)
                best.push_back(&r);
            keepLowest(best, [](const Ranked& r) { return r.cxxPointeeConstMismatches; });
            keepLowest(best, [](const Ranked& r) { return r.refPtrConstMismatches; });
            keepLowest(best, [](const Ranked& r) { return r.mutableRefPreference; });
            keepLowest(best, [](const Ranked& r) { return -r.moveScore; });
            keepFewestConstRefTemporaries(best);
            preferCallbackConstSpelling(best);
            preferCxxDefaultWrapperForSameDeclaration(best);
            return finish(settle(best, /*legacyLastWins=*/false));
        }

        if (!possible.empty())
        {
            std::vector<const Ranked*> best;
            best.reserve(best.size() + possible.size());
            for (const Ranked& r : possible)
                best.push_back(&r);
            auto hasEllipsis = [](const Ranked* r) {
                return std::any_of(r->ellipsisArguments.begin(), r->ellipsisArguments.end(),
                                   [](bool ellipsis) { return ellipsis; });
            };
            if (!hasNamedArguments && !cxxRanking
                && std::any_of(best.begin(), best.end(), hasEllipsis))
            {
                std::vector<const Ranked*> ellipsisUndominated;
                for (const Ranked* r : best)
                    if (std::none_of(best.begin(), best.end(), [&](const Ranked* other) {
                            return other != r && (hasEllipsis(r) || hasEllipsis(other))
                                && dominates(*other, *r);
                        }))
                        ellipsisUndominated.push_back(r);
                if (!ellipsisUndominated.empty())
                    best = std::move(ellipsisUndominated);
            }
            keepLowest(best, [](const Ranked& r) { return r.cxxPointeeConstMismatches; });
            // Non-C++ sets keep the conversion-operator score; C++ sets use the per-argument
            // [over.match.best] sequences above, including converting constructors.
            if (!cxxRanking)
            {
                keepLowest(best, [](const Ranked& r) { return r.userConversions; });
                keepLowest(best, [](const Ranked& r) { return r.userConversionCost; });
            }
            // Prefer agreeing function-pointer shapes, then fewer integer -> bool coercions.
            keepLowest(best, [](const Ranked& r) { return r.shapeMismatches; });
            keepLowest(best, [](const Ranked& r) { return r.boolCoercions; });
            // An overload over the argument's own specialization beats a const-added one.
            keepLowest(best, [](const Ranked& r) { return r.constAddedConversions; });
            keepLowest(best, [](const Ranked& r) { return r.mutableRefPreference; });
            // `T*&` over `T*const&` for a modifiable lvalue pointer, and the reverse for a
            // pointer rvalue - the C++ ranking of the two reference bindings.
            keepLowest(best, [](const Ranked& r) { return r.refPtrConstMismatches; });
            // The candidate's tier is its WORST integer argument (0 identity, 1 promotion,
            // 2 conversion); the lowest tier wins before per-argument comparison.
            keepLowest(best, [](const Ranked& r) {
                int tier = 0;
                for (int cost : r.integerCosts)
                    if (cost > 0)
                        tier = std::max(tier, cost >= kIntegerConversionCost ? 2 : 1);
                if (r.nullPointerConversions > 0)
                    tier = 2;
                return tier;
            });
            std::vector<const Ranked*> undominated;
            for (const Ranked* r : best)
                if (std::none_of(best.begin(), best.end(),
                        [&](const Ranked* other) { return other != r && dominates(*other, *r); }))
                    undominated.push_back(r);
            // Dominance only compares positions both sides judged, so it can cycle; keep the set then.
            if (!undominated.empty())
                best = std::move(undominated);
            preferCxxDefaultWrapperForSameDeclaration(best);
            // Ruling: at the SAME conversion a by-value or rvalue-ref bind beats materializing a
            // temporary for a `const T&`. After dominance, so an identity match still wins first.
            keepLowest(best, [](const Ranked& r) { return r.constRefMaterializations; });
            keepFewestConstRefTemporaries(best);
            // Same move tie-break as the perfect tier: `d.add(1, namedLvalue)` must not silently
            // keep the `move` overload and consume the caller's variable.
            keepLowest(best, [](const Ranked& r) { return -r.moveScore; });
            // Two user-defined sequences through DIFFERENT conversion functions are ambiguous in
            // C++, never ordered - report the tie instead of taking the legacy declaration-order
            // pick, which would make the answer depend on header order.
            if (best.size() > 1 && best.front()->userConversions > 0 && tiedOut != nullptr
                && std::any_of(best.begin(), best.end(), [&](const Ranked* r) {
                       return r->userConversionNames != best.front()->userConversionNames; }))
            {
                for (const Ranked* r : best)
                    tiedOut->push_back(r->pair->second);
                return Result{};
            }
            preferCallbackConstSpelling(best);
            // A crossed native pointer tie keeps master's first-declaration legacy choice.
            const bool crossedPointerTie = best.size() == 2
                && pointerCostsCross(*best[0], *best[1]);
            return finish(settle(best, /*legacyLastWins=*/!crossedPointerTie));
        }

        // A C++ ellipsis winner still loses to a candidate C++ prefers but CFlat refuses.
        if (cxxRanking && ellipsisWinner != nullptr)
            return finish(ellipsisWinner);
        if (variadicFallback != nullptr && !cxxRanking)
        {
            if (selectedPerfectOut != nullptr
                && variadicFallback->first.size() == variadicFallback->second.Parameters.size())
            {
                FunctionSymbol fixedCandidate = variadicFallback->second;
                fixedCandidate.Variadic = false;
                const std::vector<Result> fixedOnly = {
                    Result{ variadicFallback->first, std::move(fixedCandidate) } };
                bool fixedArgsPerfect = false;
                const Result fixedSelection = ComputeOverloadFunction(
                    fixedOnly, nullptr, nullptr, &fixedArgsPerfect);
                *selectedPerfectOut = fixedSelection.second.Function != nullptr && fixedArgsPerfect;
            }
            return *variadicFallback;
        }
        // Nothing viable: the const-dropping variadic reaches the selected-candidate guard.
        if (variadicConstDropFallback != nullptr)
            return *variadicConstDropFallback;
        return {};
    }

LLVMBackend::ArgumentBinding LLVMBackend::ComputeArgumentPositions(const std::vector<std::string>& argNames,
        const std::vector<TypeAndValue>& targetArguments, bool isVariadic, size_t firstTarget,
        const std::vector<cflat_cinterop::RawDefaultArg>* defaults)
{
        ArgumentBinding binding;

        if (firstTarget > targetArguments.size())
            return binding;

        const size_t inputSize = argNames.size();
        const size_t paramSize = targetArguments.size() - firstTarget;

        if (!isVariadic && inputSize > paramSize)
            return binding;
        if (inputSize < paramSize
            && (defaults == nullptr || defaults->size() < targetArguments.size()))
            return binding;

        binding.PosMap.assign(inputSize, -1);
        std::vector<bool> usedTargetMap(paramSize);

        // Pass 1: named arguments - resolve to their fixed-param position by name.
        for (size_t posIndex = 0; posIndex < inputSize; posIndex++)
        {
            if (argNames[posIndex].empty())
                continue;

            auto it = std::find_if(targetArguments.begin() + firstTarget, targetArguments.end(),
                [&](const auto& typeAndName) { return argNames[posIndex] == typeAndName.VariableName; });

            if (it == targetArguments.end())
            {
                binding.UnknownName = true;
                binding.FailedName = argNames[posIndex];
                return binding;
            }

            size_t slot = (size_t)std::distance(targetArguments.begin() + firstTarget, it);
            // A second named argument for the same parameter would leave another slot unbound,
            // so the caller would read a default-constructed argument. Reject instead.
            if (usedTargetMap[slot])
            {
                binding.DuplicateName = true;
                binding.FailedName = argNames[posIndex];
                return binding;
            }
            usedTargetMap[slot] = true;
            binding.PosMap[posIndex] = (int64_t)(firstTarget + slot);
        }

        // Pass 2: unnamed arguments - assign to the next free fixed-param slot; for
        // variadic targets, arguments that overflow the fixed params go to trailing slots.
        size_t targetIndex = 0;
        size_t nextVariadicIdx = paramSize;

        for (size_t posIndex = 0; posIndex < inputSize; posIndex++)
        {
            if (!argNames[posIndex].empty())
                continue;

            bool assigned = false;
            while (targetIndex < paramSize)
            {
                if (!usedTargetMap[targetIndex])
                {
                    binding.PosMap[posIndex] = (int64_t)(firstTarget + targetIndex);
                    usedTargetMap[targetIndex] = true;
                    targetIndex++;
                    assigned = true;
                    break;
                }
                targetIndex++;
            }

            if (!assigned)
            {
                if (!isVariadic)
                    return binding;
                binding.PosMap[posIndex] = (int64_t)(firstTarget + nextVariadicIdx++);
            }
        }

        if (std::find(binding.PosMap.begin(), binding.PosMap.end(), -1) != binding.PosMap.end())
            return binding;
        if (inputSize < paramSize)
        {
            for (size_t i = firstTarget; i < targetArguments.size(); ++i)
                if (!usedTargetMap[i - firstTarget] && (*defaults)[i].kind.empty())
                    return binding;
        }

        binding.Ok = true;
        return binding;
    }

// T142: a `default` argument never binds a reference, move or owning-sink parameter.
bool LLVMBackend::IsReferenceOrSinkParameter(const TypeAndValue& param)
{
        if (param.IsAlias || param.IsRvalueRef || param.IsCxxRefToPointer || param.CxxConstRef()) return true;
        if (param.IsMove || param.IsAdopt || param.IsUnique) return true;
        // Sink flags are inferred on scalars too; only a sink of an owning type (or pointer) refuses.
        return (param.IsOwningSink || param.IsConsumeInferredSink)
            && (param.Pointer || IsOwningValueOrClosureType(param.TypeName));
}

// T142: the reason a `default` argument cannot bind this parameter; empty when it can (plain by-value).
std::string LLVMBackend::DefaultArgumentRefusal(const TypeAndValue& param)
{
        const bool foreignCxxValue = !param.Pointer && !param.IsAlias && !param.IsRvalueRef
            && !param.IsCxxRefToPointer && !param.CxxConstRef()
            && IsForeignNontrivialCxxClass(param.TypeName);
        if (!foreignCxxValue && IsReferenceOrSinkParameter(param))
            return "is a reference, move or owning-sink parameter";
        if (param.IsFatInterfaceValue() || param.IsArrayView || param.IsFunctionPointer)
            return "is not a plain value parameter";
        if (!IsKnownTypeName(param.TypeName)) return "has no concrete type";
        return {};
}

/*
 * T142: `default` as a call argument names no type; the by-value parameter it binds supplies the
 * value, the same one `T x = default;` gives (GenerateDefaultValue). Native structs always have one,
 * so no struct parameter is refused for lacking a constructor.
 */
std::vector<LLVMBackend::DefaultArgumentCandidate> LLVMBackend::ClassifyDefaultArgument(
        const std::string& functionName, const std::vector<std::string>& argNames, size_t argIndex,
        size_t firstTarget, const std::string& receiverType)
{
        std::vector<DefaultArgumentCandidate> result;
        auto it = functionTable.find(functionName);
        if (it == functionTable.end()) return result;
        const size_t totalArgs = firstTarget + argNames.size();
        for (const auto& cand : it->second)
        {
                // C++ overloads keep their own conversion rules; only native overloads take `default` here.
                if (cand.IsCxx) continue;
                // A free call never reaches a method, and a method call only its own receiver's methods.
                if (receiverType.empty() ? cand.IsMethod
                    : (cand.Parameters.empty() || cand.Parameters.front().TypeName != receiverType))
                    continue;
                if (cand.Variadic ? cand.Parameters.size() > totalArgs : cand.Parameters.size() != totalArgs)
                    continue;
                auto binding = ComputeArgumentPositions(argNames, cand.Parameters, cand.Variadic, firstTarget);
                if (!binding.Ok || argIndex >= binding.PosMap.size()) continue;
                const int64_t slot = binding.PosMap[argIndex];
                if (slot < 0 || slot >= (int64_t)cand.Parameters.size()) continue;
                const auto& param = cand.Parameters[slot];
                DefaultArgumentCandidate entry;
                entry.Symbol = &cand;
                entry.Slot = slot;
                entry.Refusal = DefaultArgumentRefusal(param);
                result.push_back(std::move(entry));
        }
        // A method that can take `default` hides same-named free UFCS takers. When every method refuses,
        // the free takers stay, as ordinary resolution falls back to them.
        if (!receiverType.empty() && std::any_of(result.begin(), result.end(),
                [](const DefaultArgumentCandidate& e) { return e.Symbol->IsMethod && e.Refusal.empty(); }))
                std::erase_if(result, [](const DefaultArgumentCandidate& e) { return !e.Symbol->IsMethod; });
        return result;
}

std::vector<LLVMBackend::NamedVariable> LLVMBackend::MatchFunction(const std::vector<LLVMBackend::NamedVariable>& inputArguments, const std::vector<LLVMBackend::TypeAndValue>& targetArguments, bool isVariadic, bool probe, const std::vector<cflat_cinterop::RawDefaultArg>* defaults)
{
        std::vector<std::string> argNames;
        argNames.reserve(inputArguments.size());
        for (const auto& input : inputArguments)
            argNames.push_back(input.TypeAndValue.VariableName);

        auto binding = ComputeArgumentPositions(argNames, targetArguments, isVariadic, 0, defaults);
        if (!binding.Ok)
        {
            // LogError does not return, so a reported failure never falls through to the
            // reconstruction below - and an unbound slot can therefore never reach a caller.
            if (!probe && binding.UnknownName)
                LogErrorMessage("named argument '{}' does not match any parameter", { binding.FailedName });
            if (!probe && binding.DuplicateName)
                LogErrorMessage("duplicate named argument '{}'", { binding.FailedName });
            return {};
        }

        // Reconstruct arguments in matched order. firstTarget is 0 here, so every PosMap entry
        // indexes the result directly.
        std::vector<LLVMBackend::NamedVariable> result;
        result.reserve(inputArguments.size());
        for (size_t target = 0; target < targetArguments.size(); ++target)
            for (size_t input = 0; input < inputArguments.size(); ++input)
                if (binding.PosMap[input] == (int64_t)target)
                {
                    result.push_back(inputArguments[input]);
                    break;
                }
        if (isVariadic)
            for (size_t input = 0; input < inputArguments.size(); ++input)
                if ((size_t)binding.PosMap[input] >= targetArguments.size())
                    result.push_back(inputArguments[input]);
        return result;
    }

llvm::Value* LLVMBackend::TryEmitAtomicBuiltin(const std::string& name, const std::vector<llvm::Value*>& args)
{
        using namespace llvm;
        auto& ctx = *context;

        // MSVC's _Interlocked* names are clang builtins with no linkable library symbol.
        // Lower the Windows API's seq_cst operations directly to the equivalent LLVM atomic.
        if (name.starts_with("_Interlocked"))
        {
            if (args.empty() || args[0] == nullptr) return nullptr;
            // Exact <op><width> spellings only: _InterlockedCompareExchange128 (a 16-byte CAS with
            // four operands), _Interlockedbittestandset and friends keep the plain extern path.
            const std::string_view rest = std::string_view(name).substr(std::string_view("_Interlocked").size());
            std::string_view opName, suffix;
            for (std::string_view candidate : {"CompareExchange", "ExchangeAdd", "Exchange", "Increment",
                                               "Decrement", "And", "Or", "Xor"})
            {
                if (rest.starts_with(candidate)) { opName = candidate; suffix = rest.substr(candidate.size()); break; }
            }
            const bool pointer = suffix == "Pointer";
            const bool incDec = opName == "Increment" || opName == "Decrement";
            const bool exchangeOp = opName == "Exchange" || opName == "CompareExchange";
            unsigned width = 32;
            if (suffix == "8" && !incDec) width = 8;
            else if (suffix == "16") width = 16;
            else if (suffix == "64") width = 64;
            else if (opName.empty() || !(suffix.empty() || (pointer && exchangeOp))) return nullptr;
            if (pointer && args.size() < 2) return nullptr;
            Type* valueType = pointer ? args[1]->getType() : IntegerType::get(ctx, width);
            auto integerArg = [&](size_t i) -> Value* {
                if (i >= args.size()) return nullptr;
                if (args[i]->getType() == valueType) return args[i];
                return builder->CreateIntCast(args[i], valueType, true, "interlocked_arg");
            };
            const AtomicOrdering order = AtomicOrdering::SequentiallyConsistent;
            AtomicRMWInst::BinOp op;
            Value* operand = nullptr;
            bool returnsNew = false;
            const bool increment = opName == "Increment";
            const bool decrement = opName == "Decrement";
            if (increment || decrement)
            {
                op = AtomicRMWInst::Add;
                operand = ConstantInt::get(valueType, increment ? 1 : -1, true);
                returnsNew = true;
            }
            else if (opName == "ExchangeAdd")
            {
                op = AtomicRMWInst::Add;
                operand = integerArg(1);
            }
            else if (opName == "Exchange")
            {
                op = AtomicRMWInst::Xchg;
                operand = pointer ? args[1] : integerArg(1);
            }
            else if (opName == "And")
            {
                op = AtomicRMWInst::And;
                operand = integerArg(1);
            }
            else if (opName == "Or")
            {
                op = AtomicRMWInst::Or;
                operand = integerArg(1);
            }
            else if (opName == "Xor")
            {
                op = AtomicRMWInst::Xor;
                operand = integerArg(1);
            }
            else if (opName == "CompareExchange")
            {
                if (args.size() < 3) return nullptr;
                Value* exchange = pointer ? args[1] : integerArg(1);
                Value* comparand = pointer ? args[2] : integerArg(2);
                auto* pair = builder->CreateAtomicCmpXchg(args[0], comparand, exchange,
                    MaybeAlign(), order, order, SyncScope::System);
                return builder->CreateExtractValue(pair, 0, "interlocked_old");
            }
            else return nullptr;

            if (operand == nullptr) return nullptr;
            Value* old = builder->CreateAtomicRMW(op, args[0], operand, MaybeAlign(), order,
                                                   SyncScope::System);
            return returnsNew
                ? builder->CreateAdd(old, operand, "interlocked_new") : old;
        }

        // arg[0] is always the pointer to the _value field (i64* or i32*)
        if (name == "__atomic_counter_increment" || name == "__atomic_counter_decrement" ||
            name == "__atomic_counter_add")
        {
            // atomicrmw add/sub relaxed ptr, delta -> returns old value; we return old+delta
            Value* ptr   = args[0];
            Value* delta = (name == "__atomic_counter_decrement")
                ? ConstantInt::get(Type::getInt64Ty(ctx), -1)
                : (args.size() > 1 ? args[1] : ConstantInt::get(Type::getInt64Ty(ctx), 1));
            auto op = AtomicRMWInst::Add;  // decrement passes delta -1: add(-1) == sub
            auto* old = builder->CreateAtomicRMW(op, ptr, delta,
                MaybeAlign(), AtomicOrdering::Monotonic);
            // return old + delta (new value)
            return builder->CreateAdd(old, delta, "atomic_new");
        }
        if (name == "__atomic_counter_read")
        {
            Value* ptr = args[0];
            auto* li = builder->CreateLoad(Type::getInt64Ty(ctx), ptr, "atomic_load");
            li->setAtomic(AtomicOrdering::SequentiallyConsistent);
            li->setAlignment(Align(8));
            return li;
        }
        if (name == "__atomic_flag_test_and_set")
        {
            Value* ptr = args[0];
            auto* one = ConstantInt::get(Type::getInt32Ty(ctx), 1);
            // xchg acquire: returns old value; 0 means we acquired the flag
            auto* old = builder->CreateAtomicRMW(AtomicRMWInst::Xchg, ptr, one,
                MaybeAlign(), AtomicOrdering::Acquire);
            // return true if old was 1 (flag was already set = contention)
            return builder->CreateICmpNE(old, ConstantInt::get(Type::getInt32Ty(ctx), 0), "was_set");
        }
        if (name == "__atomic_flag_clear")
        {
            Value* ptr = args[0];
            auto* zero = ConstantInt::get(Type::getInt32Ty(ctx), 0);
            auto* si = builder->CreateStore(zero, ptr);
            si->setAtomic(AtomicOrdering::Release);
            si->setAlignment(Align(4));
            return ConstantInt::get(Type::getInt32Ty(ctx), 0); // void: unused
        }
        if (name == "__atomic_i32_load" || name == "__atomic_i64_load")
        {
            bool is64 = (name == "__atomic_i64_load");
            Value* ptr = args[0];
            auto* ty = is64 ? Type::getInt64Ty(ctx) : Type::getInt32Ty(ctx);
            auto* li = builder->CreateLoad(ty, ptr, "atomic_load");
            li->setAtomic(AtomicOrdering::SequentiallyConsistent);
            li->setAlignment(is64 ? Align(8) : Align(4));
            return li;
        }
        if (name == "__atomic_i32_store" || name == "__atomic_i64_store")
        {
            bool is64 = (name == "__atomic_i64_store");
            Value* ptr = args[0];
            Value* val = args[1];
            auto* si = builder->CreateStore(val, ptr);
            si->setAtomic(AtomicOrdering::SequentiallyConsistent);
            si->setAlignment(is64 ? Align(8) : Align(4));
            return ConstantInt::get(Type::getInt32Ty(ctx), 0); // void: unused
        }
        if (name == "__atomic_i32_cas" || name == "__atomic_i64_cas")
        {
            bool is64 = (name == "__atomic_i64_cas");
            Value* ptr      = args[0];
            Value* expected = args[1];
            Value* desired  = args[2];
            auto* result = builder->CreateAtomicCmpXchg(ptr, expected, desired,
                MaybeAlign(),
                AtomicOrdering::AcquireRelease,
                AtomicOrdering::Monotonic);
            // extract the success bit (second element of {T, i1})
            return builder->CreateExtractValue(result, 1, "cas_ok");
        }
        if (name == "__atomic_release_store_i32" || name == "__atomic_release_store_i64" || name == "__atomic_release_store_flag")
        {
            bool is64   = (name == "__atomic_release_store_i64");
            bool isFlag = (name == "__atomic_release_store_flag");
            Value* ptr = args[0];
            Value* val = args[1];
            // bool is i1 in LLVM; atomic ops require byte-sized types - widen to i32.
            if (isFlag)
                val = builder->CreateZExt(val, Type::getInt32Ty(ctx), "flag_i32");
            auto* si = builder->CreateStore(val, ptr);
            si->setAtomic(AtomicOrdering::Release);
            si->setAlignment(is64 ? Align(8) : Align(4));
            return ConstantInt::get(Type::getInt32Ty(ctx), 0); // void: unused
        }
        if (name == "__atomic_acquire_load_i32" || name == "__atomic_acquire_load_i64" || name == "__atomic_acquire_load_flag")
        {
            bool is64   = (name == "__atomic_acquire_load_i64");
            bool isFlag = (name == "__atomic_acquire_load_flag");
            Value* ptr = args[0];
            auto* ty = is64 ? Type::getInt64Ty(ctx) : Type::getInt32Ty(ctx);
            auto* li = builder->CreateLoad(ty, ptr, "atomic_acq_load");
            li->setAtomic(AtomicOrdering::Acquire);
            li->setAlignment(is64 ? Align(8) : Align(4));
            // bool return: compare i32 result with zero.
            if (isFlag)
                return builder->CreateICmpNE(li, ConstantInt::get(Type::getInt32Ty(ctx), 0), "flag_bool");
            return li;
        }
        return nullptr; // not an atomic builtin
    }

bool LLVMBackend::RejectFuncPtrShapeMismatch(const NamedVariable& arg, const TypeAndValue& param)
{
        if (!param.IsFunctionPointer && !IsEncodedClosureType(param.TypeName))
            return false;

        const bool functionPointerReference = param.IsFunctionPointer
            && (param.IsAlias || param.IsRvalueRef);
        int paramShape = functionPointerReference ? 0 : FunctionPointerShapeOf(param, nullptr);
        int argShape = FunctionPointerShapeOf(arg.TypeAndValue, &arg);
        bool argIsNullLiteral = arg.Primary != nullptr
            && llvm::isa<llvm::ConstantPointerNull>(arg.Primary);

        const char* shapesAre = "'function<>', 'function<>*' and 'function<>[]' are three distinct "
            "shapes and none converts to another implicitly.";

        if (paramShape != 0 && argShape == 0 && !argIsNullLiteral)
        {
            // '&' produces a POINTER, so that advice is false for a view parameter.
            const char* advice = paramShape == 2
                ? "Pass a 'function<>[N]' array or another view to supply the shape it expects."
                : "Take the address with '&' to supply the shape it expects.";
            LogErrorMessage("cannot pass {} to closure parameter '{}', which expects {}: {} {}",
                { FuncPtrShapeWord(arg.TypeAndValue, &arg), param.VariableName,
                  FuncPtrShapeWord(param, nullptr), shapesAre, advice });
            return true;
        }

        if (paramShape == 0 && argShape == 2)
        {
            LogErrorMessage("cannot pass {} to closure parameter '{}', which expects {}: {} "
                "Index an element to supply the shape it expects.",
                { FuncPtrShapeWord(arg.TypeAndValue, &arg), param.VariableName,
                  FuncPtrShapeWord(param, nullptr), shapesAre });
            return true;
        }

        return false;
    }

bool LLVMBackend::RejectCodeValueIntoDataParam(const NamedVariable& arg, const TypeAndValue& param,
        const std::string& ifaceName, const std::string& methodName)
{
        // An interface parameter is left to the boxing path, exactly as the shape gate above is.
        if (param.IsInterface) return false;
        if (!CodeValueIntoDataDestination(arg, param)) return false;

        // Spelled from the DECLARED parameter, the only type the vtable slot knows.
        std::string spelling = SpellType(*this, param);
        // The cast escape is advised only where it compiles - a view rejects a raw 'T*' by its own
        // rule, and '(string)' of a raw value is itself refused.
        std::string advice = (param.Pointer && !param.IsArrayView && param.ConstArraySize == 0)
            ? spelling : std::string();
        // Unmangle the callee only on the instantiation REGISTRY, never on a bare '__' in the name.
        std::string callee = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
        callee += "." + methodName;
        std::string what = param.VariableName.empty()
            ? std::format("parameter of '{}'", callee)
            : std::format("parameter '{}' of '{}'", param.VariableName, callee);
        LogRawError(DescribeCodeValueIntoData(spelling, "pass", advice, what));
        return true;
    }

void LLVMBackend::LogUniqueCopyError(const std::string& typeName,
                                     const std::string& uniquePath) const
{
        const std::string displayType = SpellType(*this, TypeAndValue{ .TypeName = typeName });
        if (IsCoreUniqueType(typeName))
        {
            LogErrorMessage(
                "cannot copy '{}': unique<T> owns its pointee and has no deep-clone - 'move' it "
                "to transfer ownership, or clone the pointee yourself", { displayType });
            return;
        }
        if (HasTypeAnnotation(typeName, "unique"))
        {
            LogErrorMessage(
                "cannot copy '{}': it is declared '[unique]' (move-only). Write a 'copy()' method "
                "for '{}' or 'move' the value instead.", { displayType, displayType });
            return;
        }
        auto pathIsCoreUnique = [&](const auto& self, const std::string& owner,
                                    const std::string& path) -> bool {
            auto ownerIt = dataStructures.find(owner);
            if (ownerIt == dataStructures.end()) return false;
            size_t dot = path.find('.');
            std::string fieldName = dot == std::string::npos ? path : path.substr(0, dot);
            for (const auto& field : ownerIt->second.StructFields)
            {
                if (field.VariableName != fieldName) continue;
                if (dot == std::string::npos) return IsCoreUniqueType(field.TypeName);
                return self(self, field.TypeName, path.substr(dot + 1));
            }
            return false;
        };
        if (pathIsCoreUnique(pathIsCoreUnique, typeName, uniquePath))
            LogErrorMessage(
                "cannot copy '{}': its field '{}.{}' is 'unique' (a unique<T> wrapper), so it "
                "owns a raw pointer that has no generic deep-clone. A memberwise copy would share "
                "the pointer between two owners and double-free at teardown. Write a '{}' method "
                "for '{}' that clones the pointee itself, or '{}' the value to transfer ownership "
                "instead of copying it.",
                { displayType, displayType, uniquePath, "copy()", displayType, "move" });
        else
            LogErrorMessage(
                "cannot copy '{}': its field '{}.{}' is 'unique', so it owns a raw pointer that has "
                "no generic deep-clone. A memberwise copy would share the pointer between two owners "
                "and double-free at teardown. Write a '{}' method for '{}' that clones the pointee "
                "itself, or '{}' the value to transfer ownership instead of copying it.",
                { displayType, displayType, uniquePath, "copy()", displayType, "move" });
}

/*
 * Array-view PARAMETER gate, shared by the direct-call door (CreateOverloadedFunctionCall) and the
 * virtual-dispatch door (CallInterfaceMethod), which lowers a vtable slot's arguments by the same
 * ABI and so needs the same rejections. Three axes: a raw 'T*' would forge the whole-allocation
 * contract a view promises; a single VALUE is not one element of a view; a view whose
 * ELEMENT differs strides and loads with the wrong shape inside the callee.
 * Returns true when any axis logged.
 */
bool LLVMBackend::RejectArrayViewParamBinding(const NamedVariable& arg, const TypeAndValue& param,
                                              const std::string& diagnosticFunctionName)
{
        bool rejected = false;
        std::string destElement;
        std::string srcElement;
        // A view ARGUMENT may reach here as a loaded value whose TypeName is blank; recover
        // the declared element name from the named variable so the message can spell it.
        LLVMBackend::TypeAndValue argTV = arg.TypeAndValue;
        if (argTV.TypeName.empty() && !arg.CallerName.empty())
        {
            if (const NamedVariable* live = FindLiveNamedVariable(arg.CallerName))
            {
                const TypeAndValue* declared = &live->TypeAndValue;
                if (arg.FieldName.empty() && !argTV.IsArrayView && !argTV.IsSimd)
                {
                    argTV.TypeName = declared->TypeName;
                    argTV.Pointer = argTV.Pointer || declared->Pointer;
                }
                else if (arg.FieldName.empty() && declared->IsArrayView)
                    argTV.TypeName = declared->TypeName;
                // A FIELD read: CallerName names the base struct, so the element name
                // lives on the field's declaration, not on the base's TypeName.
                else if (auto base = dataStructures.find(declared->TypeName);
                         !arg.FieldName.empty() && base != dataStructures.end())
                    for (const auto& f : base->second.StructFields)
                        if (f.VariableName == arg.FieldName
                            && (f.IsArrayView
                                || (argTV.ConstArraySize != 0 && !argTV.IsArrayView
                                    && !argTV.IsSimd && f.ConstArraySize != 0 && !f.IsSimd)))
                        {
                            argTV.TypeName = f.TypeName;
                            if (!f.IsArrayView) argTV.Pointer = argTV.Pointer || f.Pointer;
                        }
            }
        }
        // A GLOBAL fixed array carries no CallerName at all, so reach its declaration through the
        // storage it was addressed from - the only handle on a global at this door.
        if (argTV.TypeName.empty() && argTV.ConstArraySize != 0 && !argTV.IsArrayView
            && !argTV.IsSimd)
            if (const TypeAndValue* declared = FindDeclaredTypeAndValueForStorage(arg.Storage);
                declared != nullptr && declared->ConstArraySize != 0 && !declared->IsArrayView
                && !declared->IsSimd)
            {
                argTV.TypeName = declared->TypeName;
                argTV.Pointer = argTV.Pointer || declared->Pointer;
            }
        // A direct `new T[n]` argument has no caller name; its element name rides the value ledger
        // that ParseNewExpression registers, so the message never spells the 'T' stand-in.
        if (argTV.TypeName.empty() && argTV.IsArrayView && arg.Primary != nullptr)
            argTV.TypeName = FindValueElementTypeName(arg.Primary);
        // The reverse ('T[] -> T*' decay) is always safe; a view argument carries IsArrayView.
        // A fixed pointer-element array is an array source too; let the element gate reshape it.
        if (param.IsArrayView && argTV.Pointer && !argTV.IsArrayView
            && !(argTV.ConstArraySize != 0 && argTV.Pointer))
        {
            // The ARGUMENT's own recorded name wins: a cast ('(int*)q') leaves TypeName empty, so
            // the declaration recovery above would spell 'q' - the type BEFORE the cast.
            std::string sourceSpelling;
            if (!arg.InferSourceTypeName.empty())
            {
                TypeAndValue inferred;
                inferred.TypeName = arg.InferSourceTypeName;
                inferred.Pointer = argTV.Pointer;
                inferred.ElemPointer = argTV.ElemPointer;
                inferred.PointerDepth = argTV.PointerDepth;
                sourceSpelling = SpellType(*this, inferred);
            }
            if (sourceSpelling.empty()) sourceSpelling = SpellType(*this, argTV);
            if (sourceSpelling.empty()) sourceSpelling = "<unknown>";
            LogErrorMessage(
                "cannot pass a raw pointer '{}' as array-view parameter '{}' ('{}') - a view "
                "must span a whole allocation (it comes only from '{}' or another '{}'); "
                "the '{} -> {}' decay is one-way",
                { sourceSpelling, param.VariableName, SpellType(*this, param),
                  "new T[n]", "T[]", "T[]", "T*" });
            rejected = true;
        }

        rejected |= RejectValueIntoArrayViewParam(argTV, param);

        // The function-value flag lives on the original argument; the loaded view does not carry it.
        if (arg.HasOriginalArgumentType && arg.OriginalArgumentType.IsFunctionPointer)
            argTV.IsFunctionPointer = true;
        if (ArrayViewElementMismatch(param, argTV, destElement, srcElement))
        {
            LogErrorMessage(
                "cannot pass an array view of '{}' as parameter '{}' of '{}', whose element "
                "is '{}' - a view indexes by its own element, so the elements must match",
                { srcElement, param.VariableName, diagnosticFunctionName, destElement });
            rejected = true;
        }
        return rejected;
}

/*
 * nullptr never binds a C++ class reference directly - only through a converting constructor,
 * and never into a function template specialization, whose class parameter was deduced (a
 * harvested `operator==<int, int>(const sp<int>&, const sp<int>&)`); the call then asks clang
 * for the template set instead.
 */
bool LLVMBackend::CxxNullCannotBindClassReference(const FunctionSymbol& candidate,
                                                  const TypeAndValue& param,
                                                  const NamedVariable& arg)
{
        if (!candidate.IsCxx || !(param.IsAlias || param.IsRvalueRef) || param.IsCxxRefToPointer
            || param.ElemPointer || !IsCxxRecord(param.TypeName))
            return false;
        return IsCxxTemplateSpecializationSymbol(candidate)
            || !CanImplicitlyConstructCxxClass(arg, param, false);
}

bool LLVMBackend::IsCxxTemplateSpecializationSymbol(const FunctionSymbol& symbol) const
{
        const std::string declared = CxxDeclarationLinkageName(symbol.UniqueName);
        if (declared.starts_with('?')) return declared.starts_with("??$");
        if (!declared.starts_with("_Z")) return false;
        llvm::ItaniumPartialDemangler demangler;
        if (demangler.partialDemangle(declared.c_str())) return false;
        char* name = demangler.getFunctionName(nullptr, nullptr);
        const bool templated = name != nullptr && std::string_view(name).ends_with('>');
        std::free(name);
        return templated;
}

bool LLVMBackend::CxxMemberIsOnlyNonConst(const std::string& recordName,
                                          const std::string& memberName,
                                          size_t argumentCount) const
{
        if (argumentCount == 0) return false;
        std::set<std::string> visited;
        auto inspect = [&](auto&& self, const std::string& typeName, bool& hasMember) -> bool {
            if (!visited.insert(typeName).second) return false;
            auto record = cxxRecordEntries_.find(typeName);
            if (record == cxxRecordEntries_.end()) return false;
            bool declaresName = false;
            bool hasConst = false, hasNonConst = false;
            for (const auto& member : record->second.members)
            {
                if (member.kind != cflat_cinterop::RawCxxMember::Instance
                    || member.name != memberName)
                    continue;
                declaresName = true;
                if (member.access != cflat_cinterop::AccessPublic) continue;
                if (member.paramTypes.size() < 1) continue;
                const size_t required = [&] {
                    size_t count = member.paramTypes.size();
                    while (count > 1 && member.defaultArgs.size() >= count
                           && !member.defaultArgs[count - 1].kind.empty())
                        --count;
                    return count;
                }();
                const bool arityFits = argumentCount >= required
                    && (member.variadic || argumentCount <= member.paramTypes.size());
                if (!arityFits) continue;
                (member.isConst ? hasConst : hasNonConst) = true;
            }
            const size_t explicitArgumentCount = argumentCount - 1;
            for (const auto& [templateName, templates] : cxxFunctionTemplates_)
                for (const auto& member : templates)
                {
                    if (member.kind != cflat_cinterop::RawFunctionTemplate::InstanceMember
                        || member.owner != typeName || member.memberName != memberName
                        || explicitArgumentCount < member.minArity
                        || explicitArgumentCount > member.maxArity)
                        continue;
                    declaresName = true;
                    (member.isConst ? hasConst : hasNonConst) = true;
                }
            if (declaresName)
            {
                hasMember = true;
                return hasNonConst && !hasConst;
            }
            bool inheritedOnlyNonConst = false;
            size_t inheritedMatches = 0;
            for (const auto& base : record->second.bases)
            {
                if (base.access != cflat_cinterop::AccessPublic || base.isVirtual) continue;
                bool baseHasMember = false;
                const bool baseOnlyNonConst = self(self, base.name, baseHasMember);
                if (baseHasMember)
                {
                    ++inheritedMatches;
                    inheritedOnlyNonConst = baseOnlyNonConst;
                }
            }
            hasMember = inheritedMatches != 0;
            return inheritedMatches == 1 && inheritedOnlyNonConst;
        };
        bool hasMember = false;
        return inspect(inspect, recordName, hasMember);
}

int LLVMBackend::CxxSpellingCv(std::string_view spelling)
{
        int cv = 0;
        while (!spelling.empty())
        {
            while (!spelling.empty() && std::isspace((unsigned char)spelling.front()))
                spelling.remove_prefix(1);
            if (spelling.starts_with("const "))
            {
                cv |= 1;
                spelling.remove_prefix(6);
            }
            else if (spelling.starts_with("volatile "))
            {
                cv |= 2;
                spelling.remove_prefix(9);
            }
            else if (spelling.starts_with("class ") || spelling.starts_with("struct "))
                spelling.remove_prefix(spelling.starts_with("class ") ? 6 : 7);
            else
                break;
        }
        return cv;
}

bool LLVMBackend::CxxReferenceCvIsKnown(const FunctionSymbol& candidate, size_t index,
                                        const std::string& spelling) const
{
        if (spelling.empty()) return false;
        if (!candidate.IsCxxTemplateSpecialization) return true;
        auto templates = cxxFunctionTemplates_.find(candidate.SourceName);
        if (templates == cxxFunctionTemplates_.end()) return false;
        bool foundTemplateParameter = false;
        for (const auto& functionTemplate : templates->second)
        {
            size_t parameterIndex = index;
            if (functionTemplate.kind == cflat_cinterop::RawFunctionTemplate::InstanceMember)
            {
                if (parameterIndex == 0) continue;
                --parameterIndex;
            }
            if (parameterIndex >= functionTemplate.forwardingReferenceParameters.size()) continue;
            foundTemplateParameter = true;
            if (functionTemplate.forwardingReferenceParameters[parameterIndex] != 0) return false;
        }
        return foundTemplateParameter;
}

/*
 * [dcl.init.ref] for a C++ `T&&` parameter: a cv object of T (or of a class derived from T)
 * binds only when the reference's own cv covers it (`const T&&`). The one rule behind every
 * candidate set - call, member, operator, derived-to-base - via CxxReferenceDropsCv. A
 * forwarding-reference parameter and a constructor forwarding wrapper deduce cv, never refuse.
 */
bool LLVMBackend::CxxRvalueReferenceDropsObjectCv(const FunctionSymbol& candidate, size_t index,
                                                  const NamedVariable& arg) const
{
        if (!candidate.IsCxx || candidate.IsCxxConstructorForwardingWrapper
            || index >= candidate.Parameters.size())
            return false;
        const TypeAndValue& param = candidate.Parameters[index];
        if (!param.IsRvalueRef || param.ElemPointer || !IsCxxRecord(param.TypeName)) return false;
        if (arg.Primary != nullptr && JoinIsCharPointer(arg.Primary)) return false;
        const std::string& objectType = arg.TypeAndValue.TypeName;
        if (arg.TypeAndValue.ElemPointer || !IsCxxRecord(objectType)) return false;
        if (objectType != param.TypeName)
        {
            uint64_t offset = 0;
            bool inaccessible = false;
            if (!FindCxxValueBaseOffset(objectType, param.TypeName, offset, inaccessible, nullptr))
                return false;
        }
        // An lvalue never binds `T&&` at all; only an rvalue's cv is judged here.
        if (arg.CxxLvalueKind == 1 || !IsCxxRvalueReferenceArgument(arg)) return false;
        const int objectCv = CxxReceiverCv(arg);
        if (objectCv == 0) return false;
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (!CxxReferenceCvIsKnown(candidate, index, spelling)) return false;
        const int targetCv = CxxSpellingCv(spelling) | (param.CxxConstRef() ? 1 : 0)
            | (param.IsCxxPointeeVolatile ? 2 : 0);
        return CxxReferenceDropsCv(objectCv, targetCv);
}

bool LLVMBackend::CxxCandidateReferenceDropsCv(const std::vector<NamedVariable>& arguments,
                                               const FunctionSymbol& candidate) const
{
        for (size_t i = 0; i < arguments.size(); ++i)
            if (CxxRvalueReferenceDropsObjectCv(candidate, i, arguments[i])
                || CxxLvalueReferenceDropsObjectCv(candidate, i, arguments[i]))
                return true;
        return false;
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::CxxLvalueReferenceDropsObjectCv(
    const FunctionSymbol& candidate, size_t index, const NamedVariable& arg) const
{
        if (!candidate.IsCxx || index >= candidate.Parameters.size()) return false;
        const TypeAndValue& param = candidate.Parameters[index];
        if (CxxScalarReferenceDropsConst(candidate, index, arg)) return true;
        if (!param.IsAlias || param.IsRvalueRef || param.IsCxxRefToPointer || param.ElemPointer
            || !IsCxxRecord(param.TypeName))
            return false;
        if (arg.Primary != nullptr && JoinIsCharPointer(arg.Primary)) return false;
        const TypeAndValue& source = arg.TypeAndValue;
        if (source.Pointer || source.ElemPointer || !IsCxxRecord(source.TypeName)) return false;
        if (source.TypeName != param.TypeName)
        {
            uint64_t offset = 0;
            bool inaccessible = false;
            if (!FindCxxValueBaseOffset(source.TypeName, param.TypeName, offset, inaccessible, nullptr))
                return false;
        }
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (!CxxReferenceCvIsKnown(candidate, index, spelling)) return false;
        const int targetCv = CxxSpellingCv(spelling) | (param.CxxConstRef() ? 1 : 0)
            | (param.IsCxxPointeeVolatile ? 2 : 0);
        return (CxxReceiverCv(arg) & 1) != 0 && (targetCv & 1) == 0;
}

/*
 * CXXCALL7: [dcl.init.ref] 5.3 - a const T lvalue (a const local, a field of a const C++ object, a
 * `const T&` result) never binds a non-const arithmetic `T&`; clang: "drops 'const' qualifier".
 * Only a declared reference: a deduction wrapper's `T&` may be `const T&` in C++.
 */
LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::CxxScalarReferenceDropsConst(
    const FunctionSymbol& candidate, size_t index, const NamedVariable& arg) const
{
        if (!candidate.IsCxx || index >= candidate.Parameters.size()
            || candidate.UniqueName.starts_with("__cflat_tpl_"))
            return false;
        const TypeAndValue& param = candidate.Parameters[index];
        if (!param.IsAlias || param.IsRvalueRef || param.IsCxxRefToPointer || param.ElemPointer
            || param.CxxConstRef() || param.PointeeConstBit() || IsCxxRecord(param.TypeName))
            return false;
        // A method's `T&` parameter can be a non-pointer alias: its referent is the same type.
        TypeAndValue referent = ScalarArgumentReferent(param);
        if (!param.Pointer)
        {
            referent.DropCxxRef();
            referent.IsAlias = false;
        }
        const std::string referentEnum = ResolveEnumTypeName(referent.TypeName);
        if (referent.Pointer || referent.IsAlias || (referentEnum.empty() && !referent.IsPrimitive()))
            return false;
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (!CxxReferenceCvIsKnown(candidate, index, spelling) || (CxxSpellingCv(spelling) & 1) != 0)
            return false;
        const TypeAndValue& at = arg.TypeAndValue;
        if (at.Pointer || at.ElemPointer || at.IsArrayView || at.ConstArraySize > 0 || at.IsFunctionPointer
            || at.IsSimd || arg.BaseType == nullptr || !IsProvenCxxScalarLvalue(arg))
            return false;
        if (!referentEnum.empty())
        {
            if (ResolveEnumTypeName(at.TypeName) != referentEnum) return false;
        }
        else
        {
            if (at.IsScopedEnum || enumBackingTypes.count(at.TypeName) != 0 || !ResolveEnumTypeName(at.TypeName).empty())
                return false;
            // A scalar lvalue's C++ type, as RankCxxConversionSequences identifies it (an empty TypeName
            // is the lowered type's).
            std::string from = !at.TypeName.empty() ? at.TypeName : arg.InferSourceTypeName;
            if (from.empty())
                from = arg.BaseType->isIntegerTy(1) ? "bool"
                    : arg.BaseType->isIntegerTy() ? IntegerArgumentIdentity(arg)
                    : CxxArithIdentityForArgument(arg, arg.BaseType);
            if (from.empty() && (arg.BaseType->isFloatTy() || arg.BaseType->isDoubleTy()))
                from = arg.BaseType->isFloatTy() ? "float" : "double";
            if (from.empty()
                || CanonicalPrimitiveTypeName(ResolveTypeAlias(from))
                    != CanonicalPrimitiveTypeName(ResolveTypeAlias(referent.TypeName)))
                return false;
        }
        return IsCxxConstScalarSource(arg);
}

bool LLVMBackend::IsCxxConstScalarSource(const NamedVariable& arg) const
{
        // A `mutable` member and its subobjects stay writable through a const object.
        if (arg.Storage != nullptr && IsCxxMutableFieldAccess(arg.Storage)) return false;
        return arg.TypeAndValue.CxxConstRef() || CxxConstReceiverKind(arg) != 0;
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::RejectCxxConstLvalueReferenceBinding(
    const TypeAndValue& param, const NamedVariable& arg) const
{
        if (!param.IsCxxRef() || param.IsRvalueRef || param.CxxConstRef()
            || param.IsCxxRefToPointer || param.ElemPointer || !IsCxxRecord(param.TypeName))
            return;
        const TypeAndValue& source = arg.TypeAndValue;
        if (source.Pointer || source.ElemPointer || !IsCxxRecord(source.TypeName)) return;
        if (source.TypeName != param.TypeName)
        {
            uint64_t offset = 0;
            bool inaccessible = false;
            if (!FindCxxValueBaseOffset(source.TypeName, param.TypeName, offset, inaccessible, nullptr))
                return;
        }
        if ((CxxReceiverCv(arg) & 1) == 0) return;
        LogError(std::format("binding reference of type '{}' to value of type 'const {}' discards qualifiers",
            DisplayCxxClassName(param.TypeName), DisplayCxxClassName(source.TypeName)));
}

LLVM_ATTRIBUTE_NOINLINE llvm::Value* LLVMBackend::CxxFunctionValueClassReferenceArg(
    const TypeAndValue& param, const NamedVariable& arg, llvm::Value* value) const
{
        if (!param.IsCxxRef() || !param.IsAlias || param.IsRvalueRef
            || param.IsCxxRefToPointer || !IsCxxRecord(param.TypeName)
            || arg.IsRvalue || arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer
            || !IsCxxRecord(arg.TypeAndValue.TypeName)
            || ResolveTypeAlias(param.TypeName) != ResolveTypeAlias(arg.TypeAndValue.TypeName)
            || arg.Storage == nullptr)
            return value;
        return arg.Storage;
}

int LLVMBackend::CxxReturnValueCv(const FunctionSymbol& candidate)
{
        if (!candidate.IsCxx) return 0;
        std::string spelled;
        if (candidate.IsMethod && !candidate.Parameters.empty())
        {
                // An inherited member keeps its declaration in the class that declared it.
                for (const std::string& owner : { candidate.Parameters.front().TypeName,
                                                  candidate.CxxInheritedOwner })
                    if (const auto* info = owner.empty() ? nullptr : GetCxxClassInfo(owner);
                        info != nullptr && spelled.empty())
                        for (const auto& method : info->directMethods)
                            if (method.raw.linkageName == candidate.UniqueName) spelled = method.raw.retType;
        }
        else if (auto sigs = cxxFunctionSignatures_.find(candidate.SourceName);
                 sigs != cxxFunctionSignatures_.end())
                for (const CSigEntry& raw : sigs->second)
                    if (raw.linkageName == candidate.UniqueName) spelled = raw.retSpelling;
        if (spelled.find_first_of("*&") != std::string::npos) return 0;
        int cv = 0;
        std::string_view rest = spelled;
        while (true)
        {
                if (rest.starts_with("const ")) { cv |= 1; rest.remove_prefix(6); }
                else if (rest.starts_with("volatile ")) { cv |= 2; rest.remove_prefix(9); }
                else break;
        }
        return cv;
}

int LLVMBackend::CxxMemberCv(const FunctionSymbol& candidate) const
{
        int memberCv = 0;
        const bool hasDeclarationCv = candidate.IsCInteropDeclaration
            || candidate.IsDeleted || candidate.CxxConst || candidate.CxxVolatile;
        if (hasDeclarationCv)
        {
                if (candidate.CxxConst) memberCv |= 1;
                if (candidate.CxxVolatile) memberCv |= 2;
                return memberCv;
        }
        const std::string linkage = CxxDeclarationLinkageName(candidate.UniqueName);
        if (linkage.find("@@QEBA") != std::string::npos || linkage.find("@@UEBA") != std::string::npos)
                memberCv |= 1;
        if (linkage.find("@@QECA") != std::string::npos || linkage.find("@@UECA") != std::string::npos)
                memberCv |= 2;
        size_t cvAt = linkage.starts_with("_ZN") ? 3 : std::string::npos;
        while (cvAt != std::string::npos && cvAt < linkage.size()
            && (linkage[cvAt] == 'K' || linkage[cvAt] == 'V'))
        {
                memberCv |= linkage[cvAt] == 'K' ? 1 : 2;
                ++cvAt;
        }
        return memberCv;
}

bool LLVMBackend::CxxImplicitObjectRefBinds(bool receiverRvalue, const FunctionSymbol& member)
{
        if (member.CxxRefQualifier == cflat_cinterop::CxxRefQualifierLValue)
                return !receiverRvalue || (member.CxxConst && !member.CxxVolatile);
        if (member.CxxRefQualifier == cflat_cinterop::CxxRefQualifierRValue)
                return receiverRvalue;
        return true;
}

bool LLVMBackend::CxxImplicitObjectViable(int receiverCv, bool receiverRvalue,
                                          const FunctionSymbol& member) const
{
        return (receiverCv & ~CxxMemberCv(member)) == 0
            && CxxImplicitObjectRefBinds(receiverRvalue, member);
}

std::string LLVMBackend::CxxConstPointerArgumentError(
        size_t argumentIndex, const std::string& argumentName,
        const std::string& parameterName, bool cxxConstSource) const
{
        const std::string parameter = parameterName.empty()
            ? std::string() : std::format(" '{}'", parameterName);
        const char* sourceKind = cxxConstSource
            ? "C++ const pointer argument" : "const pointer argument";
        return std::format(
            "cannot pass {} {} ('{}') to mutable C++ pointer "
            "parameter{}: its pointer const qualifications are incompatible, so the parameter "
            "could write through read-only storage",
            sourceKind, argumentIndex, argumentName, parameter);
}

bool LLVMBackend::ConvertTupleArgument(NamedVariable& argument, const TypeAndValue& parameter)
{
        if (argument.TypeAndValue.Pointer || parameter.Pointer || parameter.IsAlias
            || parameter.IsRvalueRef || !argument.IsTupleLiteral)
            return false;
        const std::string sourceName = ResolveTypeAlias(argument.TypeAndValue.TypeName);
        const std::string targetName = ResolveTypeAlias(parameter.TypeName);
        if (sourceName == targetName || MangledBase(sourceName) != "tuple"
            || MangledBase(targetName) != "tuple")
            return false;
        auto source = dataStructures.find(sourceName);
        auto target = dataStructures.find(targetName);
        if (source == dataStructures.end() || target == dataStructures.end()
            || source->second.StructFields.size() != target->second.StructFields.size())
            return false;
        auto* sourceType = source->second.StructType;
        auto* targetType = target->second.StructType;
        if (sourceType == nullptr || targetType == nullptr) return false;
        llvm::Value* sourceStorage = argument.Storage;
        if (sourceStorage == nullptr)
        {
            sourceStorage = CreateAlloca(sourceType);
            builder->CreateStore(argument.Primary, sourceStorage);
        }
        auto* targetStorage = CreateAlloca(targetType);
        for (size_t i = 0; i < source->second.StructFields.size(); ++i)
        {
            const auto& from = source->second.StructFields[i];
            const auto& to = target->second.StructFields[i];
            auto* fromType = GetType(from);
            auto* toType = GetType(to);
            if (fromType == nullptr || toType == nullptr) return false;
            auto* sourceField = CreateStructGEP(sourceType, sourceStorage,
                static_cast<unsigned>(i));
            llvm::Value* value = builder->CreateLoad(fromType, sourceField);
            if (fromType != toType)
            {
                const bool nullPointerElement = i < argument.TupleLiteralElements.size()
                    && argument.TupleLiteralElements[i].IsNullptrLiteral && to.Pointer;
                if (nullPointerElement && toType->isPointerTy())
                    value = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(toType));
                else
                {
                    if (from.Pointer || to.Pointer || from.ElemPointer || to.ElemPointer
                        || !(fromType->isIntegerTy() || fromType->isFloatingPointTy())
                        || !(toType->isIntegerTy() || toType->isFloatingPointTy()))
                        return false;
                    value = ConvertScalarToType(value, toType,
                        from.IsUnsignedInteger() != -1, to.IsUnsignedInteger() != -1);
                }
            }
            auto* targetField = CreateStructGEP(targetType, targetStorage,
                static_cast<unsigned>(i));
            builder->CreateStore(value, targetField);
        }
        argument.Storage = targetStorage;
        argument.Primary = builder->CreateLoad(targetType, targetStorage);
        argument.BaseType = targetType;
        argument.TypeAndValue = TypeAndValue{ .TypeName = targetName };
        argument.IsRvalue = true;
        return true;
}

bool LLVMBackend::IsCxxBraceScalarCallType(const std::string& typeName) const
{
        const std::string resolved = ResolveTypeAlias(typeName);
        if (resolved.empty() || IsCxxRecord(resolved)) return false;
        const TypeAndValue type{ .TypeName = resolved };
        return type.IsInteger() != -1 || type.IsFloatingPoint() != -1 || resolved == "bool";
}

LLVMBackend::TypeAndValue LLVMBackend::CxxBraceReferencePointerType(const TypeAndValue& parameter)
{
        TypeAndValue pointer = parameter;
        const bool referentConst = parameter.CxxConstRef();
        if (!parameter.Pointer)
        {
            pointer.Pointer = true;
            pointer.PointerDepth = 1;
        }
        pointer.IsAlias = false;
        pointer.IsRvalueRef = false;
        pointer.CxxRefLevel = -1;
        pointer.ConstMask = referentConst ? 1u : 0u;
        pointer.VariableName.clear();
        return pointer;
}

bool LLVMBackend::CxxBraceCallClassTempParameter(const FunctionSymbol& candidate, size_t index,
        const std::vector<NamedVariable>* arguments, const std::vector<bool>* prvalueShapes) const
{
        const bool shaped = arguments == nullptr && prvalueShapes != nullptr
            && index < prvalueShapes->size() && (*prvalueShapes)[index];
        // A C++ callee only at an immovable-result capture: its by-value temp crosses the same way.
        const bool cxxCallee = arguments != nullptr && pendingCxxBraceCallCaptureCxxClassSite_ != nullptr
            && pendingCxxBraceCallCaptureCxxClassSite_ == pendingCxxBraceCallCaptureSite_;
        if ((!shaped && (arguments == nullptr || index >= arguments->size()))
            || (candidate.IsCxx && !cxxCallee) || index >= candidate.Parameters.size()
            || (!shaped && !candidate.Recipe.hasLowering)
            || (candidate.Recipe.hasLowering && index >= candidate.Recipe.paramSlots.size()))
            return false;
        const TypeAndValue& parameter = candidate.Parameters[index];
        const std::string type = ResolveTypeAlias(parameter.TypeName);
        // Caller-destroyed (Itanium) only: the temp stays on this full expression's owned list.
        if (parameter.Pointer || parameter.IsAlias || parameter.IsRvalueRef || parameter.IsArrayView
            || !IsForeignNontrivialCxxClass(type) || IsCxxParamDestroyedInCallee(type))
            return false;
        const AbiSlot* slot = candidate.Recipe.hasLowering ? &candidate.Recipe.paramSlots[index] : nullptr;
        if (slot != nullptr && (slot->kind != AbiSlot::ByVal || slot->structTy == nullptr))
            return false;
        if (shaped) return true;
        const NamedVariable& argument = (*arguments)[index];
        return !argument.TypeAndValue.Pointer
            && ResolveTypeAlias(argument.TypeAndValue.TypeName) == type
            && (IsOwnedCxxPrvalueArgument(argument, slot->structTy)
                || (!candidate.IsCxx && !parameter.IsMove && !parameter.IsOwningSink
                    && !parameter.IsConsumeInferredSink && CxxBraceCallCopiedClassLvalue(argument, type))
                || (!candidate.IsCxx && IsCxxBraceWrapperBuiltCall(argument)));
}

bool LLVMBackend::IsCxxBraceWrapperBuiltCall(const NamedVariable& argument) const
{
        // A captured C++ call (AGGELIDE4): the brace wrapper runs it and passes its temporary's address.
        return argument.IsCxxDirectConstruction && argument.CxxDeferredTernaryShape.starts_with("@F1")
            && !argument.TypeAndValue.Pointer;
}

bool LLVMBackend::CxxBraceCallCopiedClassLvalue(const NamedVariable& argument, const std::string& type) const
{
        // A plain named object the call copies: no move, last-use consume, early copy or default.
        return argument.Storage != nullptr && argument.Storage->getType()->isPointerTy()
            && !argument.IsRvalue && !argument.IsCxxPrvalueTemp && !argument.IsExplicitMove
            && !argument.CxxParamLastUse && !argument.UncopyableStructLastUse
            && argument.CxxEarlyCopySlot == nullptr && !argument.IsDefaultParamForward
            && argument.CxxDefaultInitIndex == -1 && argument.FieldName.empty() && !argument.IsElementAccess
            && !argument.TypeAndValue.Pointer && !argument.TypeAndValue.IsAlias
            && !argument.TypeAndValue.IsRvalueRef && !argument.TypeAndValue.IsMove
            && cxxInPlaceConvertedSlots_.count(argument.Storage) == 0
            && ResolveTypeAlias(argument.TypeAndValue.TypeName) == type && IsCopyableType(type);
}

bool LLVMBackend::CxxBraceCallClassLvalueParameter(const FunctionSymbol& candidate, size_t index,
        const std::vector<NamedVariable>* arguments) const
{
        if (!candidate.IsCxx || arguments == nullptr || index >= arguments->size()
            || index >= candidate.Parameters.size() || pendingCxxBraceCallCaptureCxxClassSite_ == nullptr
            || pendingCxxBraceCallCaptureCxxClassSite_ != pendingCxxBraceCallCaptureSite_)
            return false;
        const TypeAndValue& parameter = candidate.Parameters[index];
        const NamedVariable& argument = (*arguments)[index];
        const std::string type = ResolveTypeAlias(parameter.TypeName);
        const bool reference = (parameter.IsAlias || parameter.IsCxxRef())
            && CxxBraceReferencePointerType(parameter).ValuePointerDepth() == 1;
        if ((parameter.Pointer && !reference) || parameter.IsRvalueRef || parameter.IsArrayView
            || parameter.IsFunctionPointer || parameter.IsCxxRefToPointer || parameter.IsMove
            || parameter.IsUnique || !IsForeignNontrivialCxxClass(type)
            || (!reference && (!IsCopyableType(type) || index >= pendingCxxBraceCallCaptureLaterQuiet_.size()
                || !pendingCxxBraceCallCaptureLaterQuiet_[index])))
            return false;
        // A named, non-const lvalue the call borrows: no move, last-use consume or temp.
        return argument.Storage != nullptr && !argument.IsRvalue && !argument.IsExplicitMove
            && !argument.CxxParamLastUse && !argument.UncopyableStructLastUse
            && !argument.TypeAndValue.Pointer && !argument.TypeAndValue.IsRvalueRef
            && ResolveTypeAlias(argument.TypeAndValue.TypeName) == type
            && CxxConstReceiverKind(argument) == 0;
}

bool LLVMBackend::SpellCxxCapturedCallShape(const std::string& shape,
        const std::vector<std::string>& names, std::string& expression)
{
        if (!shape.starts_with("@F1") || names.size() < 2) return false;
        std::vector<bool> dereferenced(names.size(), false);
        for (size_t at = 3; at < shape.size(); )
        {
            if (shape[at++] != '*') return false;
            const size_t begin = at;
            while (at < shape.size() && std::isdigit(static_cast<unsigned char>(shape[at]))) ++at;
            if (begin == at) return false;
            const size_t child = static_cast<size_t>(std::stoul(shape.substr(begin, at - begin)));
            if (child < 2 || child >= names.size()) return false;
            dereferenced[child] = true;
        }
        expression = names[1] + "(";
        for (size_t c = 2; c < names.size(); ++c)
            expression += std::string(c == 2 ? "" : ", ") + (dereferenced[c] ? "*" : "") + names[c];
        expression += ")";
        return true;
}

bool LLVMBackend::CxxBraceCallCaptureSignature(const FunctionSymbol& candidate,
        size_t argumentCount, const std::string& targetType, TypeAndValue& signature,
        const std::vector<NamedVariable>* arguments, bool indirectCallee,
        const std::vector<bool>* prvalueShapes) const
{
        signature = {};
        // BRACEORD: a scalar target captures a by-value scalar result of that exact type.
        const bool scalarResult = IsCxxBraceScalarCallType(targetType);
        // `indirectCallee`: an interface method dispatched through its vtable slot (no Function).
        if ((candidate.Function == nullptr && !indirectCallee) || candidate.Variadic
            || candidate.Parameters.size() != argumentCount
            || candidate.ReturnType.Pointer || candidate.ReturnType.IsAlias
            || (scalarResult && (candidate.ReturnType.IsRvalueRef || candidate.ReturnType.IsCxxRef()))
            || ResolveTypeAlias(candidate.ReturnType.TypeName) != ResolveTypeAlias(targetType)
            || (!scalarResult && (!IsForeignNontrivialCxxClass(candidate.ReturnType.TypeName)
                || !ReturnsViaInPlaceSret(candidate.ReturnType.TypeName))))
            return false;

        signature = FuncPtrSigOfSymbol(candidate);
        const bool cflatMethodThis = candidate.IsMethod && !candidate.IsCxx
            && !candidate.Parameters.empty();
        if (cflatMethodThis && !signature.FuncPtrParams.empty())
        {
            auto& receiver = signature.FuncPtrParams.front();
            receiver.TypeName = "void";
            receiver.Pointer = true;
            receiver.PointerDepth = 1;
            receiver.IsAlias = false;
            receiver.IsRvalueRef = false;
        }
        std::string functionPointerSpelling;
        if (!CxxThinFunctionPointerSpelling(signature, functionPointerSpelling, false, true))
            return false;
        for (size_t i = 0; i < candidate.Parameters.size(); ++i)
        {
            const TypeAndValue& parameter = candidate.Parameters[i];
            const bool implicitThis = cflatMethodThis && i == 0;
            const bool scalar = !parameter.Pointer && !parameter.IsAlias
                && !parameter.IsRvalueRef && !parameter.IsFunctionPointer
                && !IsCxxRecord(parameter.TypeName)
                && (parameter.IsInteger() != -1 || parameter.IsFloatingPoint() != -1
                    || parameter.TypeName == "bool");
            const bool pointer = parameter.Pointer && !parameter.IsAlias
                && !parameter.IsRvalueRef && !parameter.IsArrayView
                && !parameter.IsFunctionPointer;
            // A scalar capture's lvalue reference parameter crosses as its referent's pointer.
            const bool lvalueReference = scalarResult && candidate.IsCxx && !implicitThis
                && !parameter.IsRvalueRef && !parameter.IsCxxRefToPointer
                && (parameter.IsAlias || parameter.IsCxxRef())
                && CxxBraceReferencePointerType(parameter).ValuePointerDepth() == 1;
            // A thin function pointer crosses by value, spelled as its function type.
            const bool functionPointer = parameter.IsFunctionPointer && parameter.IsThinFnPtr()
                && !parameter.Pointer && !parameter.IsAlias && !parameter.IsRvalueRef;
            const bool classTemp = !implicitThis
                && CxxBraceCallClassTempParameter(candidate, i, arguments, prvalueShapes);
            const bool classLvalue = !implicitThis && !classTemp
                && CxxBraceCallClassLvalueParameter(candidate, i, arguments);
            // An inferred sink on a class temp only move-constructs out of it; the caller still
            // destroys the temp (CxxBraceCallClassTempParameter), as the eager call does.
            if (parameter.IsMove || parameter.IsUnique
                || (!classTemp && (parameter.IsOwningSink || parameter.IsConsumeInferredSink))
                || (!implicitThis && !lvalueReference && !classTemp && !classLvalue
                    && (parameter.IsAlias || parameter.IsRvalueRef
                    || (!scalar && !pointer && !functionPointer))))
                return false;
            if (classTemp)
            {
                // The callable takes the temp's address, as the CFlat callee is lowered.
                auto& crossed = signature.FuncPtrParams[i];
                crossed.Pointer = true;
                crossed.PointerDepth = 1;
                crossed.ConstMask = 0;
                crossed.IsPointeeConst = false;
                // The address borrows the temp: an inferred sink only moves out of the object.
                crossed.IsOwningSink = false;
                crossed.IsConsumeInferredSink = false;
                crossed.IsReturnInferredSink = false;
                crossed.IsWriteInferredSink = false;
            }
            else if (functionPointer)
            {
                std::string parameterSpelling;
                if (!CxxThinFunctionPointerSpelling(parameter, parameterSpelling)) return false;
            }
            else if (classLvalue)
            {
                std::string parameterSpelling;
                TypeAndValue address{ .TypeName = ResolveTypeAlias(parameter.TypeName), .Pointer = true,
                    .PointerDepth = 1 };
                if (!CxxBraceDeferredParameterSpelling(address, parameterSpelling)) return false;
            }
            else if (!implicitThis)
            {
                std::string parameterSpelling;
                if (!CxxBraceDeferredParameterSpelling(
                        lvalueReference ? CxxBraceReferencePointerType(parameter) : parameter,
                        parameterSpelling))
                    return false;
            }
        }
        return true;
}

llvm::Value* LLVMBackend::CreateOverloadedFunctionCall(const std::string& functionNameIn, const std::vector<LLVMBackend::NamedVariable>& inputArguments, bool forceRoot,
        const std::string& displayName, const std::string& cxxMemberReceiver,
        bool postfixMemberCall, const std::string& enclosingFunctionName,
        bool allowOperatorAliasReturnStringTemp, llvm::Value* operatorReceiverStorage,
        const NamedVariable* implicitReceiver,
        const std::vector<std::string>& lexicalAggregateScopes,
        const FunctionSymbol* additionalCandidate,
        bool reportNullPointerTemplateAmbiguity,
        const std::vector<antlr4::ParserRuleContext*>* argumentContexts)
{
        std::vector<NamedVariable> arguments(inputArguments);
        for (const NamedVariable& argument : inputArguments) NoteWholeArrayAliasRead(argument);
        // These describe only the call being lowered. Clear them before overload probing so a
        // later non-C++ call cannot make a chained result reuse an earlier sret temporary.
        lastCxxRetTemp_ = nullptr;
        lastCxxRetValue_ = nullptr;
        lastCallReturnValueCv_ = 0;
        lastCallCxxClosureLenders_.clear();
        cxxVirtualBaseRefusal_.clear();
        // The call site the postfix lowering named for THIS call (nested calls already ran).
        const void* receiverCallSite = std::exchange(pendingCallSite_, nullptr);
        const std::string receiverText = std::exchange(pendingReceiverText_, std::string());
        const auto callReceiver = std::exchange(pendingCallReceiver_, std::nullopt);
        std::string functionName = ResolveQualifiedName(functionNameIn, forceRoot);
        if (!forceRoot && dataStructures.count(functionName) != 0
            && (currentFunction == nullptr || currentFunction->getName() != functionName)
            && !IsCxxRecord(functionName))
        {
            // A CFlat constructor is the first point where an unavailable C++ member default
            // becomes observable. The synthesized body was emitted at the type declaration and
            // intentionally leaves such a member zeroed until this real call is requested.
            // T272 (ruling 2026-10-15): a CFlat struct has no constructor call syntax. With arguments and
            // no parameterized constructor it is refused here, before the implicit no-arg constructor's
            // C++ members are bound (which would report the unrelated default-constructor refusal).
            if (!arguments.empty() && CFlatStructHasOnlyNoArgCtor(functionName))
            {
                const std::string spelled = SpellType(*this, TypeAndValue{ .TypeName = functionName });
                LogError(std::format("CFlat struct '{0}' has no constructor call syntax - use brace init, e.g. '{0}{{ field = value }}'",
                                     spelled));
                return nullptr;
            }
            std::string unavailableType;
            if (HasUnavailableNestedCxxDefault(functionName, &unavailableType))
            {
                std::string bindError;
                TryBindCxxImplicitDefaultCtor(unavailableType, bindError);
                if (!bindError.empty()) LogErrorMessage("{}", { bindError });
                const auto* info = GetCxxClassInfo(unavailableType);
                LogErrorMessage(
                    "C++ class '{}' has no default constructor cflat can call{}",
                    { DisplayCxxClassName(unavailableType),
                      info != nullptr && info->hasDeletedDefaultCtor
                          ? " (it is deleted)" : "" });
            }
        }
        std::string shownFunctionName = displayName;
        // Set only when THIS call attempted an implicit-conversion wrapper that was refused.
        std::string implicitConversionRefusal;
        if (shownFunctionName.empty())
        {
            shownFunctionName = dataStructures.contains(functionName)
                ? SpellType(*this, TypeAndValue{ .TypeName = functionName })
                : SpellFunctionSymbol(*this, functionName);
            if (IsCoreUniqueType(functionName))
                shownFunctionName = SpellType(*this, TypeAndValue{ .TypeName = functionName });
        }
        constexpr std::string_view globalOperatorAlias = "__cxx_free.";
        if (shownFunctionName.starts_with(globalOperatorAlias)
            && shownFunctionName.substr(globalOperatorAlias.size()).starts_with("operator"))
            shownFunctionName.erase(0, globalOperatorAlias.size());

        // Implicit `copy()` synthesis: a value type with no copy() of its own gets a memberwise
        // one generated on demand (the "every value type has an implicit copy() if undefined"
        // rule). Fires for both user `x.copy()` and the compiler's internal copy calls; an
        // existing copy() always wins (HasCopyOverloadFor). Pointers/primitives are skipped.
        if (functionName == "copy" && arguments.size() == 1
            && !arguments[0].TypeAndValue.Pointer
            && !arguments[0].TypeAndValue.TypeName.empty()
            && dataStructures.count(arguments[0].TypeAndValue.TypeName)
            && !HasCopyOverloadFor(arguments[0].TypeAndValue.TypeName))
        {
            // The closure fat type gets an env-cloning copy (not a memberwise one - both its
            // fields are pointers, which a memberwise copy would shallow-share and double-free).
            const std::string& copyType = arguments[0].TypeAndValue.TypeName;
            if (copyType == "__closure_fat_ptr")
                EnsureClosureLifetimeRegistered();
            else
            {
                if (HasTypeAnnotation(copyType, "unique"))
                {
                    LogUniqueCopyError(copyType);
                    return nullptr;
                }
                // A synthesized destructor is the ownership boundary now that unique fields
                // desugar to the real unique<T> wrapper. Keep the old unique diagnostic for the
                // unsafe ownership cases, but key memberwise-copy suppression on the destructor.
                if (HasNonTrivialDestructor(copyType))
                {
                    std::string uniquePath;
                    bool uniqueOwner = TypeOwnsUniquePointer(copyType, &uniquePath);
                    if (uniqueOwner || StructSynthCopyUnsafe(copyType))
                    {
                        if (uniqueOwner)
                            LogUniqueCopyError(copyType, uniquePath);
                        else
                            LogError(std::format(
                                "cannot copy '{}': it has a non-trivial destructor and a shallow-copied "
                                "pointer/view field but no 'copy()' method. Write a 'copy()' method that "
                                "defines independent state, or 'move' the value instead of copying it.",
                                SpellType(*this, TypeAndValue{ .TypeName = copyType })));
                        return nullptr;
                    }
                    if (IsLoweredCFlatOnlyStruct(copyType))
                    {
                        auto* valueType = GetType(TypeAndValue{ .TypeName = copyType });
                        llvm::Value* sourceSlot = arguments[0].Storage;
                        if (sourceSlot == nullptr && arguments[0].Primary == lastLoweredRetValue_)
                            sourceSlot = lastLoweredRetTemp_;
                        if (sourceSlot == nullptr)
                            if (auto* loaded = llvm::dyn_cast_or_null<llvm::LoadInst>(
                                    arguments[0].Primary);
                                loaded != nullptr && loaded->getType() == valueType)
                                sourceSlot = loaded->getPointerOperand();
                        if (sourceSlot == nullptr)
                        {
                            LogError(std::format(
                                "cannot copy struct '{}' for synthesized copy operation: source has "
                                "no address", copyType));
                            return nullptr;
                        }
                        auto* resultSlot = AllocaAtEntry(valueType, nullptr, "lowered.copy");
                        if (!EmitLoweredMemberwiseCopy(copyType, valueType, resultSlot, sourceSlot,
                                                       "in synthesized copy"))
                            return nullptr;
                        lastCallReturnType = TypeAndValue{ copyType, "", false };
                        auto* resultValue = builder->CreateLoad(valueType, resultSlot,
                                                               "lowered.copy.value");
                        lastLoweredRetTemp_ = resultSlot;
                        lastLoweredRetValue_ = resultValue;
                        return resultValue;
                    }
                    GetOrCreateMemberwiseCopy(copyType);
                }
                // A POD struct has no destructor and uses the bitwise fallback below.
            }
        }

        // Bitwise-copy fallback. The copy is deep only for an OWNING value type (string, a struct
        // with owning fields, a container, a closure), all handled above by the memberwise synth /
        // closure copy / unique error, or by a real copy() overload found in resolution below. Every
        // OTHER value reaching copy() - a pointer (incl. an interface pointer), a thin function
        // value, an enum, a primitive, a POD struct - has no deep-copy: the copy is the same bits
        // (it shares any pointee). Return them bitwise here, mirroring how '.~()' gracefully no-ops
        // on these types (GetOrCreateFullDestructor returns null). Firing before resolution also lets
        // list<enum>/list<IShape> copy() resolve and keeps a thin function off __closure_fat_ptr.copy.
        // arguments[0] is read only after the size==1 short-circuit (a 0-arg call must not index it).
        // A pointer copy is always a bitwise share (it copies the address, not the pointee), even
        // when the pointee type owns resources - so a pointer bypasses the owning / real-copy
        // guards that only apply to a by-value receiver.
        if (functionName == "copy" && arguments.size() == 1
            && arguments[0].TypeAndValue.TypeName != "__closure_fat_ptr"
            && (arguments[0].TypeAndValue.Pointer
                || (!IsOwningValueType(arguments[0].TypeAndValue.TypeName)
                    && !HasRealCopyOverloadFor(arguments[0].TypeAndValue.TypeName))))
        {
            const auto& arg = arguments[0];
            // A bitwise copy has the receiver's own type; publish it so the caller classifies the
            // result correctly (e.g. keeps IsInterface, so it binds to an interface parameter).
            lastCallReturnType = arg.TypeAndValue;
            // Interface element: the slot holds a bare fat {vtable,data} value. Load that from
            // Storage (Primary is a mis-classified single pointer) so it binds an interface param.
            if (arg.TypeAndValue.IsInterface && arg.Storage != nullptr)
                return CreateLoad(GetFatPtrType(), arg.Storage);
            if (arg.Primary != nullptr)
                return arg.Primary;
            if (arg.Storage != nullptr)
                return arg.BaseType && arg.UnionFieldType == nullptr
                    ? static_cast<llvm::Value*>(CreateLoad(arg.BaseType, arg.Storage))
                    : LoadArgStorage(arg);
        }

        // Deferred C++ binding: complete this name's overload set before resolving against it.
        if (TryBindCxxFunction(functionName)) { /* bound now, or already was */ }
        std::string bareMemberName = functionName;
        if (const size_t dot = bareMemberName.find_last_of('.'); dot != std::string::npos)
            bareMemberName.erase(0, dot + 1);
        std::string receiverType = implicitReceiver != nullptr
            ? implicitReceiver->TypeAndValue.TypeName
            : arguments.empty() ? std::string() : arguments.front().TypeAndValue.TypeName;
        if (receiverType.empty() && !arguments.empty() && arguments.front().BaseType)
            if (auto* receiverStruct = llvm::dyn_cast<llvm::StructType>(
                    arguments.front().BaseType))
                receiverType = receiverStruct->getName().str();
        // Compiler-synthesized member calls (view decay size/data) name lazy C++ members too.
        if ((postfixMemberCall || !cxxMemberReceiver.empty() || implicitReceiver != nullptr)
            && IsCxxRecord(receiverType))
            EnsureCxxMemberProjected(receiverType, bareMemberName);
        // Rank the full C++ member set together so all receiver cv-qualifiers participate.
        const std::string constTwinPrefix = CxxConstTwinName("");
        bool rankReceiverConstTwinWithMixed = false;
        if ((!arguments.empty() || implicitReceiver != nullptr)
            && !bareMemberName.starts_with(constTwinPrefix)
            && IsCxxRecord(receiverType))
        {
            EnsureCxxMemberProjected(receiverType, bareMemberName);
            const std::string twinName = CxxConstTwinName(bareMemberName);
            if (auto twin = functionTable.find(twinName); twin != functionTable.end())
            {
                bool twinFits = false;
                for (const auto& candidate : twin->second)
                    if (candidate.IsCxx && candidate.IsMethod && !candidate.Parameters.empty()
                        && candidate.Parameters.front().TypeName == receiverType)
                        twinFits = true;
                if (twinFits)
                {
                    const bool hasStaticMember = IsCxxStaticMethod(receiverType, bareMemberName);
                    if (!hasStaticMember)
                    {
                        if (auto plain = functionTable.find(bareMemberName);
                            plain != functionTable.end())
                        {
                            std::vector<FunctionSymbol> plainMembers;
                            for (const auto& candidate : plain->second)
                                if (candidate.IsCxx
                                    && (candidate.IsMethod
                                        || candidate.UniqueName.starts_with("__cflat_udc_"))
                                    && !candidate.Parameters.empty()
                                    && candidate.Parameters.front().TypeName == receiverType
                                    && std::none_of(twin->second.begin(), twin->second.end(),
                                           [&](const FunctionSymbol& t) {
                                               return t.UniqueName == candidate.UniqueName
                                                   && !t.Parameters.empty()
                                                   && t.Parameters.front().TypeName == receiverType;
                                           }))
                                plainMembers.push_back(candidate);
                            for (auto& candidate : plainMembers)
                                twin->second.push_back(std::move(candidate));
                        }
                        return CreateOverloadedFunctionCall(twinName, inputArguments, forceRoot,
                            displayName.empty() ? shownFunctionName : displayName,
                            cxxMemberReceiver, postfixMemberCall, enclosingFunctionName,
                            allowOperatorAliasReturnStringTemp, operatorReceiverStorage,
                            implicitReceiver, lexicalAggregateScopes);
                    }
                    rankReceiverConstTwinWithMixed = postfixMemberCall
                        && functionName == bareMemberName;
                }
            }
        }
        const bool receiverHasCxxMember = (postfixMemberCall || !cxxMemberReceiver.empty())
            && !receiverType.empty()
            && CxxClassHasMemberNamed(receiverType, bareMemberName);
        const bool receiverHasCflatArrowMember = postfixMemberCall
            && !receiverType.empty() && !bareMemberName.empty()
            && !IsCxxRecord(receiverType)
            && HasArrowOverloadFor(receiverType)
            && TypeHasMember(receiverType, bareMemberName);
        auto originalFuncSym = functionTable.find(functionName);
        auto funcSym = originalFuncSym;
        std::vector<FunctionSymbol> receiverMemberCandidates;
        std::vector<FunctionSymbol> receiverCflatOwnCandidates;
        std::vector<FunctionSymbol> lexicalMethodCandidates;
        std::vector<FunctionSymbol> lexicalAggregateCandidates;
        const auto bareMemberSet = functionTable.find(bareMemberName);
        for (const auto& scope : lexicalAggregateScopes)
        {
            if (bareMemberSet != functionTable.end())
            {
                for (const auto& candidate : bareMemberSet->second)
                    if (candidate.IsMethod && !candidate.Parameters.empty()
                        && candidate.Parameters.front().TypeName == scope)
                    {
                        lexicalMethodCandidates.push_back(candidate);
                        lexicalAggregateCandidates.push_back(candidate);
                    }
            }
            const auto staticSet = functionTable.find(scope + "." + bareMemberName);
            if (staticSet != functionTable.end())
                for (const auto& candidate : staticSet->second)
                    lexicalAggregateCandidates.push_back(candidate);
            if (!lexicalAggregateCandidates.empty()) break;
        }
        if (implicitReceiver != nullptr && bareMemberSet != functionTable.end())
        {
            const std::string& lexicalType = implicitReceiver->TypeAndValue.TypeName;
            for (const auto& candidate : bareMemberSet->second)
            {
                if (!candidate.IsMethod || candidate.Parameters.empty()) continue;
                const std::string& ownerType = candidate.Parameters.front().TypeName;
                if (ownerType == lexicalType
                    || (candidate.IsCxx && IsCxxBaseOf(ownerType, lexicalType)))
                    if (std::none_of(lexicalMethodCandidates.begin(), lexicalMethodCandidates.end(),
                            [&](const FunctionSymbol& existing) {
                                return existing.UniqueName == candidate.UniqueName;
                            }))
                    {
                        lexicalMethodCandidates.push_back(candidate);
                        lexicalAggregateCandidates.push_back(candidate);
                    }
            }
            if (!lexicalMethodCandidates.empty() || !lexicalAggregateCandidates.empty())
                funcSym = bareMemberSet;
        }
        if (funcSym == functionTable.end() && !lexicalAggregateCandidates.empty()
            && bareMemberSet != functionTable.end())
            funcSym = bareMemberSet;
        if ((postfixMemberCall || receiverHasCxxMember) && !arguments.empty()
            && bareMemberSet != functionTable.end())
        {
            for (const auto& candidate : bareMemberSet->second)
            {
                if (candidate.Parameters.empty()) continue;
                const std::string& ownerType = candidate.Parameters.front().TypeName;
                if (candidate.IsMethod)
                {
                    if (ownerType == receiverType
                        || (candidate.IsCxx && !receiverType.empty()
                            && IsCxxBaseOf(ownerType, receiverType)))
                        receiverMemberCandidates.push_back(candidate);
                    if (!candidate.IsCxx && ownerType == receiverType)
                        receiverCflatOwnCandidates.push_back(candidate);
                }
                else if (!candidate.IsMethod && !candidate.IsCxx
                    && !candidate.UniqueName.starts_with("__cflat_tpl_")
                    && !candidate.UniqueName.starts_with("__cflat_free_")
                    && !candidate.Parameters.empty()
                    && candidate.Parameters.front().TypeName == receiverType)
                    receiverCflatOwnCandidates.push_back(candidate);
            }
            if (receiverHasCxxMember && !receiverMemberCandidates.empty())
                funcSym = bareMemberSet;
        }
        if (funcSym == functionTable.end())
        {
            if (!lexicalAggregateCandidates.empty())
                for (const auto& scope : lexicalAggregateScopes)
                {
                    auto staticSet = functionTable.find(scope + "." + bareMemberName);
                    if (staticSet != functionTable.end())
                    {
                        funcSym = staticSet;
                        break;
                    }
                }
        }
        if (funcSym == functionTable.end())
        {
            if (TryBindCxxImplicitArgumentConversions(functionName, arguments))
                return CreateOverloadedFunctionCall(StripCxxConstTwin(functionName), inputArguments,
                                                    forceRoot, displayName, cxxMemberReceiver,
                                                    postfixMemberCall, enclosingFunctionName,
                                                    allowOperatorAliasReturnStringTemp,
                                                    operatorReceiverStorage,
                                                    implicitReceiver, lexicalAggregateScopes);
            if (std::string refusal = GetCxxBindingRefusal(functionName); !refusal.empty())
                LogErrorMessage(refusal);
            else if (displayName.empty())
                LogErrorMessage("unknown function '{}'", { shownFunctionName });
            else
                LogErrorMessage("unknown generic function '{}'", { displayName });
            return nullptr;
        }

        const std::vector<FunctionSymbol>* candidateSet = &funcSym->second;
        if (!lexicalAggregateCandidates.empty())
            candidateSet = &lexicalAggregateCandidates;
        else if (!lexicalMethodCandidates.empty())
            candidateSet = &lexicalMethodCandidates;
        const bool cxxReceiverHasMember = !cxxMemberReceiver.empty()
            && CxxClassHasMemberNamed(cxxMemberReceiver, bareMemberName);
        if ((postfixMemberCall || cxxReceiverHasMember) && !arguments.empty())
        {
            const auto& shadowCandidates = originalFuncSym != functionTable.end()
                ? originalFuncSym->second : funcSym->second;
            const bool currentFreeFunctionIsCandidate = std::any_of(
                shadowCandidates.begin(), shadowCandidates.end(), [&](const auto& candidate) {
                    return !candidate.IsMethod && candidate.Function != nullptr
                        && candidate.Function == currentFunction;
                });
            const std::string enclosingShortName = enclosingFunctionName.substr(
                enclosingFunctionName.find_last_of('.') == std::string::npos ? 0
                    : enclosingFunctionName.find_last_of('.') + 1);
            const bool enclosingFreeFunctionIsCandidate = !enclosingShortName.empty()
                && std::any_of(shadowCandidates.begin(), shadowCandidates.end(),
                    [&](const auto& candidate) {
                        const size_t sourceDot = candidate.SourceName.find_last_of('.');
                        const std::string sourceShortName = candidate.SourceName.substr(
                            sourceDot == std::string::npos ? 0 : sourceDot + 1);
                        return !candidate.IsMethod && sourceShortName == enclosingShortName;
                    });
            const bool receiverFirstFreeFunctionIsCandidate = !arguments.empty()
                && std::any_of(shadowCandidates.begin(), shadowCandidates.end(),
                    [&](const auto& candidate) {
                        return !candidate.IsMethod && !candidate.IsCxx
                            && !candidate.UniqueName.starts_with("__cflat_tpl_")
                            && !candidate.UniqueName.starts_with("__cflat_free_")
                            && !candidate.Parameters.empty()
                            && candidate.Parameters.front().TypeName == receiverType;
                    });
            // CFlat arrow wrappers keep own methods and receiver-first free functions.
            if (receiverHasCflatArrowMember)
                candidateSet = &receiverCflatOwnCandidates;
            // C++ unique_ptr and other C++ records keep their existing own-member resolution.
            else if (!receiverMemberCandidates.empty()
                && (currentFreeFunctionIsCandidate || enclosingFreeFunctionIsCandidate
                    || (receiverHasCxxMember && receiverFirstFreeFunctionIsCandidate)
                    || (receiverHasCxxMember && !CxxUniquePtrPointee(receiverType).empty())))
                candidateSet = &receiverMemberCandidates;
        }
        // For a static/instance C++ overload name, rank this receiver's methods together.
        // The bare-name table may also contain unrelated CFlat overloads, which disables C++ ranking.
        if (rankReceiverConstTwinWithMixed && !receiverMemberCandidates.empty())
            candidateSet = &receiverMemberCandidates;
        // A C++ member call never reaches a CFlat function whose first param is not the receiver;
        // left in the bare-name set it makes the set mixed and disables clang's ranking.
        std::vector<FunctionSymbol> cxxReceiverOnlyCandidates;
        auto foreignCflatCandidate = [&](const FunctionSymbol& candidate) {
            return !candidate.IsCxx && !candidate.UniqueName.starts_with("__cflat_")
                && (candidate.Parameters.empty()
                    || ResolveTypeAlias(candidate.Parameters.front().TypeName)
                        != ResolveTypeAlias(receiverType));
        };
        if (receiverHasCxxMember && !receiverMemberCandidates.empty()
            && std::any_of(candidateSet->begin(), candidateSet->end(), foreignCflatCandidate))
        {
            for (const auto& candidate : *candidateSet)
                if (!foreignCflatCandidate(candidate))
                    cxxReceiverOnlyCandidates.push_back(candidate);
            candidateSet = &cxxReceiverOnlyCandidates;
        }
        std::vector<FunctionSymbol> joinedCandidateSet;
        const auto receiverConstTwinSet = rankReceiverConstTwinWithMixed
            ? functionTable.find(CxxConstTwinName(bareMemberName)) : functionTable.end();
        const bool hasReceiverConstTwin = receiverConstTwinSet != functionTable.end()
            && std::any_of(receiverConstTwinSet->second.begin(), receiverConstTwinSet->second.end(),
                [&](const FunctionSymbol& candidate) {
                    return candidate.IsCxx && candidate.IsMethod
                        && !candidate.Parameters.empty()
                        && candidate.Parameters.front().TypeName == receiverType;
                });
        if (additionalCandidate != nullptr || hasReceiverConstTwin)
        {
            joinedCandidateSet = *candidateSet;
            if (hasReceiverConstTwin)
                for (const auto& candidate : receiverConstTwinSet->second)
                    if (candidate.IsCxx && candidate.IsMethod
                        && !candidate.Parameters.empty()
                        && candidate.Parameters.front().TypeName == receiverType
                        && std::none_of(joinedCandidateSet.begin(), joinedCandidateSet.end(),
                            [&](const FunctionSymbol& existing) {
                                return existing.UniqueName == candidate.UniqueName;
                            }))
                        joinedCandidateSet.push_back(candidate);
            if (additionalCandidate != nullptr
                && std::none_of(joinedCandidateSet.begin(), joinedCandidateSet.end(),
                    [&](const auto& candidate) {
                        return candidate.UniqueName == additionalCandidate->UniqueName;
                    }))
                joinedCandidateSet.push_back(*additionalCandidate);
            candidateSet = &joinedCandidateSet;
        }
        const NamedVariable* nativeReceiverConstSource = callReceiver.has_value()
            ? &*callReceiver : implicitReceiver;
        auto isReceiverNativeMethod = [&](const FunctionSymbol& candidate) {
            return candidate.IsMethod && !candidate.IsCxx && !candidate.Parameters.empty()
                && ResolveTypeAlias(candidate.Parameters.front().TypeName)
                    == ResolveTypeAlias(receiverType);
        };
        const bool constNativeReceiver = nativeReceiverConstSource != nullptr
            && (nativeReceiverConstSource->TypeAndValue.ConstMask & 1u) != 0;
        const bool hasConstNativeOverload = constNativeReceiver
            && std::any_of(candidateSet->begin(), candidateSet->end(), [&](const auto& candidate) {
                return isReceiverNativeMethod(candidate) && candidate.IsExplicitConstMethod();
            });
        std::vector<FunctionSymbol> constReceiverCandidates;
        std::vector<FunctionSymbol> constReceiverNonConstCandidates;
        if (hasConstNativeOverload)
        {
            for (const auto& candidate : *candidateSet)
            {
                const bool isNativeMethod = candidate.IsMethod && !candidate.IsCxx
                    && !candidate.Parameters.empty();
                if (isNativeMethod && !isReceiverNativeMethod(candidate)) continue;
                if (isReceiverNativeMethod(candidate) && !candidate.IsExplicitConstMethod())
                    constReceiverNonConstCandidates.push_back(candidate);
                if (!isReceiverNativeMethod(candidate) || candidate.IsExplicitConstMethod())
                    constReceiverCandidates.push_back(candidate);
            }
            candidateSet = &constReceiverCandidates;
        }
        std::vector<FunctionSymbol> cxxOperatorCandidates;
        // Free C++ operators dropped because a const receiver cannot bind their non-const `T&`
        // parameter: kept for the no-overload diagnostic, which names them and the const reason.
        std::vector<FunctionSymbol> refusedCxxOperatorCandidates;
        // Unary operators too: a derived `operator-(int)` hides the base's unary `operator-()`.
        if (functionName.starts_with("operator") && !arguments.empty()
            && !arguments.front().TypeAndValue.TypeName.empty())
        {
            const std::string& operatorReceiver = arguments.front().TypeAndValue.TypeName;
            auto inheritedOperatorIsVisible = [&](const FunctionSymbol& candidate) {
                std::string inheritedOwner = candidate.CxxInheritedOwner;
                if (inheritedOwner.empty())
                    for (const auto& [owner, info] : cxxClasses_)
                    {
                        if (owner == operatorReceiver
                            || !IsCxxBaseOf(owner, operatorReceiver))
                            continue;
                        const bool declaresCandidate = std::any_of(
                            info.directMethods.begin(), info.directMethods.end(),
                            [&](const CxxClassInfo::Method& method) {
                                return method.raw.name == functionName
                                    && !method.raw.isUsingShadow
                                    && method.raw.linkageName == candidate.UniqueName;
                            });
                        if (declaresCandidate)
                        {
                            inheritedOwner = owner;
                            break;
                        }
                    }
                if (inheritedOwner.empty()) return true;
                std::unordered_set<std::string> visited;
                std::function<bool(const std::string&)> reachesOwner =
                    [&](const std::string& current) {
                    if (current == inheritedOwner) return true;
                    if (!visited.insert(current).second) return false;
                    const CxxClassInfo* info = GetCxxClassInfo(current);
                    if (info == nullptr) return false;
                    // A class that names the function hides the bases' overloads of it, except the
                    // one a using-declaration here names: that one continues toward its owner.
                    const bool namesFunction = std::any_of(
                        info->directMethods.begin(), info->directMethods.end(),
                        [&](const CxxClassInfo::Method& method) {
                            return method.raw.name == functionName;
                        });
                    const bool namesCandidate = std::any_of(
                        info->directMethods.begin(), info->directMethods.end(),
                        [&](const CxxClassInfo::Method& method) {
                            return method.raw.name == functionName
                                && method.raw.isUsingShadow
                                && method.raw.linkageName == candidate.UniqueName;
                        });
                    if (namesFunction && !namesCandidate) return false;
                    for (const CxxClassInfo::BaseRef& base : info->bases)
                    {
                        if (base.access != cflat_cinterop::AccessPublic) continue;
                        const std::string baseName = ResolveCxxBaseIdentity(base);
                        if (!baseName.empty() && reachesOwner(baseName)) return true;
                    }
                    return false;
                };
                return reachesOwner(operatorReceiver);
            };
            const bool cxxOperatorReceiver = IsCxxRecord(operatorReceiver);
            // The unary caller already ranked member against free and kept only the member(s).
            const auto& pinnedMembers = arguments.front().CxxPinnedMemberNames;
            for (const FunctionSymbol& candidate : *candidateSet)
            {
                if (!pinnedMembers.empty()
                    && std::find(pinnedMembers.begin(), pinnedMembers.end(), candidate.UniqueName)
                        == pinnedMembers.end())
                    continue;
                if (cxxOperatorReceiver && candidate.IsCxx && !candidate.IsMethod
                    && !candidate.Parameters.empty()
                    && IsCxxRecord(candidate.Parameters.front().TypeName)
                    && candidate.Parameters.front().TypeName != operatorReceiver
                    && !IsCxxBaseOf(candidate.Parameters.front().TypeName, operatorReceiver))
                {
                    NamedVariable receiverValue = arguments.front();
                    receiverValue.TypeAndValue.TypeName = operatorReceiver;
                    receiverValue.TypeAndValue.Pointer = false;
                    receiverValue.TypeAndValue.IsAlias = false;
                    receiverValue.BaseType = GetType(receiverValue.TypeAndValue);
                    if (!CanImplicitlyConstructCxxClass(receiverValue,
                                                        candidate.Parameters.front()))
                    {
                        if ((CxxReceiverCv(arguments.front()) & 1) != 0)
                            refusedCxxOperatorCandidates.push_back(candidate);
                        continue;
                    }
                }
                if (candidate.IsCxx && candidate.IsMethod && !candidate.Parameters.empty()
                    && candidate.Parameters.front().TypeName != operatorReceiver)
                    continue;
                // A native member operator of another type is never a C++ receiver's operator; left
                // in, it still matched (list<string>::operator[]) and switched off the all-C++ ranking.
                if (cxxOperatorReceiver && !candidate.IsCxx && candidate.IsMethod
                    && !candidate.Parameters.empty()
                    && candidate.Parameters.front().TypeName != operatorReceiver)
                    continue;
                if (candidate.IsCxx && candidate.IsMethod
                    && !inheritedOperatorIsVisible(candidate))
                    continue;
                cxxOperatorCandidates.push_back(candidate);
            }
            candidateSet = &cxxOperatorCandidates;
        }
        std::vector<FunctionSymbol> defaultCandidates;
        const size_t overloadArity = arguments.size() + (lexicalMethodCandidates.empty() ? 0 : 1);
        if (!cxxDefaultWrapperRequests_.empty()
            && std::any_of(candidateSet->begin(), candidateSet->end(), [&](const auto& candidate) {
                return candidate.UniqueName.starts_with("__cflat_dflt_")
                    || (candidate.IsCxx && !candidate.DefaultArguments.empty()
                        && candidate.Parameters.size() > overloadArity);
            }))
        {
            defaultCandidates = *candidateSet;
            PrepareCxxDefaultCandidates(defaultCandidates, overloadArity);
            candidateSet = &defaultCandidates;
        }
        std::vector<FunctionSymbol> arrayPointerCandidates;
        bool normalizedArrayPointerCandidate = false;
        for (const FunctionSymbol& candidate : *candidateSet)
        {
            FunctionSymbol normalized = candidate;
            if (normalized.IsCxx)
                for (size_t i = 0; i < normalized.Parameters.size(); ++i)
                {
                    const std::string spelling = CxxReferenceParameterSpelling(normalized, i);
                    const size_t close = spelling.find(")[");
                    if (close == std::string::npos) continue;
                    const size_t open = spelling.rfind('(', close);
                    if (open == std::string::npos
                        || spelling.substr(open + 1, close - open - 1).find('*') == std::string::npos)
                        continue;
                    TypeAndValue arrayPointer;
                    if (!MapCTypeToTypeAndValue(spelling, arrayPointer, true)
                        || !arrayPointer.Pointer)
                        continue;
                    const uint64_t arrayBound = CxxPointerToArrayBound(spelling);
                    if (arrayBound > 0)
                        arrayPointer.ConstInnerDimensions.push_back(arrayBound);
                    const size_t declaratorOpen = spelling.rfind('(', close);
                    const bool constElement = declaratorOpen != std::string::npos
                        && spelling.substr(0, declaratorOpen).find("const") != std::string::npos;
                    arrayPointer.SetPointeeConstBit(constElement);
                    arrayPointer.VariableName = normalized.Parameters[i].VariableName;
                    arrayPointer.IsAlias = spelling.find('&') != std::string::npos;
                    if (arrayPointer.IsAlias)
                    {
                        arrayPointer.IsCxxRefToPointer = true;
                        arrayPointer.MarkCxxRef();
                        arrayPointer.SetCxxConstRef(
                            CxxParamIsConstPointerReference(spelling, arrayPointer));
                    }
                    normalized.Parameters[i] = std::move(arrayPointer);
                    normalizedArrayPointerCandidate = true;
                }
            arrayPointerCandidates.push_back(std::move(normalized));
        }
        if (normalizedArrayPointerCandidate) candidateSet = &arrayPointerCandidates;
        const auto& candidates = *candidateSet;
        std::vector<NamedVariable> cxxArguments;
        if (std::any_of(candidates.begin(), candidates.end(), [](const FunctionSymbol& candidate) {
                return candidate.IsCxx;
            }))
        {
            cxxArguments = arguments;
            for (auto& arg : cxxArguments)
                NormalizeCxxCharPointerJoin(*this, arg);
        }
        auto hasImplicitIntegerPointerArg = [&](const FunctionSymbol& candidate,
                                               const std::vector<NamedVariable>& callArgs) {
            if (candidate.IsCxx) return false;
            for (size_t i = 0; i < callArgs.size() && i < candidate.Parameters.size(); ++i)
            {
                const auto& arg = callArgs[i];
                const auto& from = arg.HasOriginalArgumentType
                    ? arg.OriginalArgumentType : arg.TypeAndValue;
                if (IsImplicitIntegerPointeePointerConversion(
                        from, candidate.Parameters[i], /*includeDepthMismatch*/ false))
                    return true;
            }
            return false;
        };
        /*
         * `obj.f(args)` where the C++ class declares f both static and non-static: C++ selects
         * over both sets, the static's implicit object matching any receiver. Score each static
         * overload with the receiver's own `this` slot prepended (a tie on that argument); a
         * static winner is the qualified call `Owner.f(args)` - the receiver, already evaluated,
         * is dropped as the implicit object.
         */
        if (postfixMemberCall && !arguments.empty() && !receiverType.empty()
            && functionName == bareMemberName && IsCxxStaticMethod(receiverType, bareMemberName))
        {
            const std::string staticName = receiverType + "." + bareMemberName;
            const auto staticSet = functionTable.find(staticName);
            const FunctionSymbol* thisShape = nullptr;
            // The receiver's own `this` slot: the name's set also holds other classes' methods.
            for (const auto& c : candidates)
                if (c.IsMethod && !c.Parameters.empty()
                    && c.Parameters.front().TypeName == receiverType) { thisShape = &c; break; }
            for (const auto& c : candidates)
                if (thisShape == nullptr && c.IsMethod && !c.Parameters.empty()) thisShape = &c;
            if (staticSet != functionTable.end() && thisShape != nullptr)
            {
                std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> mixed;
                std::unordered_set<std::string> staticLinkage;
                auto score = [&](const FunctionSymbol& sym) {
                    const auto& callArguments = sym.IsCxx ? cxxArguments : arguments;
                    auto matched = MatchFunction(callArguments, sym.Parameters, sym.Variadic, true,
                                                 &sym.DefaultArguments);
                    if (!matched.empty()) mixed.emplace_back(std::move(matched), sym);
                };
                for (const auto& c : candidates) score(c);
                for (const FunctionSymbol& s : staticSet->second)
                {
                    FunctionSymbol shaped = s;
                    shaped.Parameters.insert(shaped.Parameters.begin(), thisShape->Parameters.front());
                    if (!shaped.DefaultArguments.empty())
                        shaped.DefaultArguments.insert(shaped.DefaultArguments.begin(),
                                                       cflat_cinterop::RawDefaultArg{});
                    staticLinkage.insert(s.UniqueName);
                    score(shaped);
                }
                if (!mixed.empty())
                {
                    const auto winner = ComputeOverloadFunction(mixed).second;
                    if (!winner.Parameters.empty() && staticLinkage.count(winner.UniqueName) != 0)
                    {
                        std::vector<NamedVariable> rest(arguments.begin() + 1, arguments.end());
                        return CreateOverloadedFunctionCall(staticName, rest, forceRoot, displayName,
                                                            {}, false, enclosingFunctionName,
                                                            false, nullptr, nullptr, {});
                    }
                }
            }
        }

        std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> resolvedCandidate;
        auto usesImplicitReceiver = [&](const FunctionSymbol& candidate) {
            if (implicitReceiver == nullptr || candidate.Parameters.empty()) return false;
            if (candidate.IsMethod) return !lexicalMethodCandidates.empty();
            return lexicalMethodCandidates.empty() && arguments.empty()
                && candidate.Parameters.front().Pointer
                && candidate.Parameters.front().TypeName
                    == implicitReceiver->TypeAndValue.TypeName;
        };
        auto isCFlatDefaultParamWrapper = [](const FunctionSymbol& candidate) {
            return candidate.DefaultArguments.size() > candidate.Parameters.size()
                && candidate.DefaultArguments[candidate.Parameters.size()].kind
                    == "cflat_default_param_wrapper";
        };
        auto hasCallerEvaluableClassDefault = [&](const FunctionSymbol& wrapper,
                                                   const std::vector<NamedVariable>& callArguments) {
            std::vector<std::string> argumentNames;
            argumentNames.reserve(callArguments.size());
            for (const NamedVariable& argument : callArguments)
                argumentNames.push_back(argument.TypeAndValue.VariableName);
            for (const FunctionSymbol& declaration : candidates)
            {
                if (declaration.IsCxx || isCFlatDefaultParamWrapper(declaration)
                    || declaration.SourceName != wrapper.SourceName
                    || declaration.IsMethod != wrapper.IsMethod
                    || declaration.Parameters.size() <= wrapper.Parameters.size())
                    continue;
                std::vector<TypeAndValue> prefix(
                    declaration.Parameters.begin(),
                    declaration.Parameters.begin() + wrapper.Parameters.size());
                if (ComputeMangledName(declaration.SourceName, declaration.ReturnType,
                        prefix, wrapper.Variadic) != wrapper.UniqueName)
                    continue;

                const ArgumentBinding binding = ComputeArgumentPositions(
                    argumentNames, declaration.Parameters, declaration.Variadic, 0,
                    &declaration.DefaultArguments);
                if (!binding.Ok) continue;
                std::vector<bool> supplied(declaration.Parameters.size(), false);
                for (int64_t position : binding.PosMap)
                    if (position >= 0 && static_cast<size_t>(position) < supplied.size())
                        supplied[static_cast<size_t>(position)] = true;
                bool hasOmittedClassDefault = false;
                bool allOmittedHaveFactories = true;
                for (size_t i = 0; i < declaration.Parameters.size(); ++i)
                {
                    if (supplied[i]) continue;
                    if (activeCFlatDefaultArgumentEvaluations.contains(
                            { declaration.UniqueName, i }))
                        return false;
                    if (i >= declaration.DefaultArguments.size()
                        || declaration.DefaultArguments[i].kind != "cflat_callsite")
                    {
                        allOmittedHaveFactories = false;
                        break;
                    }
                    // The inline default reads earlier formals unconverted: an argument that still
                    // needs a conversion to its formal's type keeps the call on the wrapper.
                    if (auto contexts = cflatDefaultArgumentContexts.find(declaration.UniqueName);
                        contexts != cflatDefaultArgumentContexts.end() && i < contexts->second.size()
                        && contexts->second[i].InlineReadsFormal)
                    {
                        bool exactArguments = true;
                        for (size_t k = 0; k < callArguments.size() && k < binding.PosMap.size(); ++k)
                        {
                            const int64_t position = binding.PosMap[k];
                            if (position < 0
                                || static_cast<size_t>(position) >= declaration.Parameters.size())
                                continue;
                            if (declaration.IsMethod && position == 0) continue;   // the receiver
                            TypeAndValue formal = declaration.Parameters[static_cast<size_t>(position)];
                            const NamedVariable& actual = callArguments[k];
                            if (!formal.Pointer) { formal.IsAlias = false; formal.IsRvalueRef = false; }
                            llvm::Type* formalType = GetType(formal);
                            llvm::Type* actualType = actual.BaseType != nullptr ? actual.BaseType
                                : actual.Primary != nullptr ? actual.Primary->getType() : nullptr;
                            // An integer literal is typed by its smallest fit; it widens losslessly.
                            const bool widenedLiteral = formalType != nullptr && actualType != nullptr
                                && formalType->isIntegerTy() && actualType->isIntegerTy()
                                && llvm::isa_and_nonnull<llvm::ConstantInt>(actual.Primary)
                                && actualType->getIntegerBitWidth() <= formalType->getIntegerBitWidth();
                            if (formalType == nullptr || (actualType != formalType && !widenedLiteral)
                                || (formal.Pointer && (actual.TypeAndValue.TypeName != formal.TypeName
                                    || actual.TypeAndValue.PointerDepth != formal.PointerDepth)))
                                exactArguments = false;
                        }
                        if (!exactArguments)
                        {
                            allOmittedHaveFactories = false;
                            break;
                        }
                    }
                    const TypeAndValue& param = declaration.Parameters[i];
                    if ((!param.Pointer && !param.IsAlias && !param.IsRvalueRef
                            && HasCxxClassMember(param.TypeName))
                        || IsNativeCallSiteDefaultParam(param))
                        hasOmittedClassDefault = true;
                }
                if (!allOmittedHaveFactories || !hasOmittedClassDefault) continue;
                // The call site defers a by-value C++ object default that follows a C++ argument it
                // cannot prove an owned prvalue (an omitted earlier default may yield an lvalue). Every
                // later default then waits for the deferred pass, which lowers only scalars and C++
                // objects: any other later kind keeps the whole call on the wrapper (in order).
                {
                    auto cxxByValue = [&](size_t index) {
                        const TypeAndValue& p = declaration.Parameters[index];
                        return !p.Pointer && !p.IsAlias && !p.IsRvalueRef
                            && IsForeignNontrivialCxxClass(p.TypeName);
                    };
                    auto deferredLowerable = [&](size_t index) {
                        const TypeAndValue& p = declaration.Parameters[index];
                        return cxxByValue(index) || (p.IsPrimitive() && !p.Pointer && !p.IsAlias
                            && !p.IsRvalueRef && !p.IsArrayView);
                    };
                    std::vector<const NamedVariable*> explicitAt(declaration.Parameters.size(), nullptr);
                    for (size_t k = 0; k < callArguments.size() && k < binding.PosMap.size(); ++k)
                        if (binding.PosMap[k] >= 0
                            && static_cast<size_t>(binding.PosMap[k]) < explicitAt.size())
                            explicitAt[static_cast<size_t>(binding.PosMap[k])] = &callArguments[k];
                    bool unprovenCxxBefore = false;
                    bool deferred = false;
                    bool outOfOrder = false;
                    for (size_t i = 0; i < declaration.Parameters.size() && !outOfOrder; ++i)
                    {
                        if (!supplied[i])
                        {
                            if (deferred && !deferredLowerable(i)) outOfOrder = true;
                            if (cxxByValue(i) && unprovenCxxBefore) deferred = true;
                        }
                        if (!cxxByValue(i)) continue;
                        llvm::Type* slotTy = i < declaration.Recipe.paramSlots.size()
                            ? declaration.Recipe.paramSlots[i].structTy : nullptr;
                        if (!supplied[i] || explicitAt[i] == nullptr
                            || !IsOwnedCxxPrvalueArgument(*explicitAt[i], slotTy))
                            unprovenCxxBefore = true;
                    }
                    if (outOfOrder) continue;
                }
                if (!callArguments.empty()
                    && MatchFunction(callArguments, declaration.Parameters, declaration.Variadic,
                                     true, &declaration.DefaultArguments).empty())
                    continue;
                return true;
            }
            return false;
        };

        for (const auto& candidate : candidates)
        {
            std::vector<NamedVariable> candidateArguments = candidate.IsCxx
                ? cxxArguments : arguments;
            if (usesImplicitReceiver(candidate))
                candidateArguments.insert(candidateArguments.begin(), *implicitReceiver);
            if (!activeCFlatDefaultArgumentEvaluations.empty()
                && !isCFlatDefaultParamWrapper(candidate))
            {
                std::vector<std::string> argumentNames;
                argumentNames.reserve(candidateArguments.size());
                for (const NamedVariable& argument : candidateArguments)
                    argumentNames.push_back(argument.TypeAndValue.VariableName);
                const ArgumentBinding binding = ComputeArgumentPositions(
                    argumentNames, candidate.Parameters, candidate.Variadic, 0,
                    &candidate.DefaultArguments);
                if (binding.Ok)
                {
                    std::vector<bool> supplied(candidate.Parameters.size(), false);
                    for (int64_t position : binding.PosMap)
                        if (position >= 0 && static_cast<size_t>(position) < supplied.size())
                            supplied[static_cast<size_t>(position)] = true;
                    bool reentersDefault = false;
                    for (size_t i = 0; i < supplied.size(); ++i)
                        if (!supplied[i] && activeCFlatDefaultArgumentEvaluations.contains(
                                { candidate.UniqueName, i }))
                        {
                            reentersDefault = true;
                            break;
                        }
                    if (reentersDefault) continue;
                }
            }
            if (isCFlatDefaultParamWrapper(candidate)
                && hasCallerEvaluableClassDefault(candidate, candidateArguments))
                continue;
            if (candidate.IsCxx)
                for (size_t i = 0; i < candidateArguments.size()
                     && i < candidate.Parameters.size(); ++i)
                    if (IsCxxFixedArrayArgument(candidateArguments[i])
                        && CxxArrayReferenceSpelling(candidate, i))
                    {
                        candidateArguments[i].OriginalArgumentType =
                            candidateArguments[i].TypeAndValue;
                        candidateArguments[i].HasOriginalArgumentType = true;
                    }
            if (receiverHasCflatArrowMember
                && hasImplicitIntegerPointerArg(candidate, candidateArguments))
                continue;
            if (candidate.Variadic)
            {
                // Route through MatchFunction so named fixed params are reordered correctly.
                // probe=true: a LOSING candidate's named-arg mismatch must not hard-error
                // out of this loop while a later candidate might still match - see the
                // non-probed re-run below for how the diagnostic is recovered when nothing
                // scores at all.
                auto matched = MatchFunction(candidateArguments, candidate.Parameters, true, true,
                                              &candidate.DefaultArguments);
                if (matched.size() > 0)
                {
                    resolvedCandidate.emplace_back(std::move(matched), candidate);
                    // Keep collecting overload siblings so fixed-parameter ranking can compare them.
                }
                else if (candidateArguments.empty() && candidate.Parameters.empty() && candidate.IsCxx)
                {
                    // `f(...)` is viable with zero actual arguments. MatchFunction's empty
                    // result cannot distinguish that valid bind from a failed bind.
                    resolvedCandidate.emplace_back(candidateArguments, candidate);
                }
            }
            else if (candidateArguments.size() == 0)
            {
                auto binding = ComputeArgumentPositions({}, candidate.Parameters, false, 0,
                                                        &candidate.DefaultArguments);
                if (binding.Ok)
                {
                    // An exact wrapper for a class-typed default is needed for calls such as
                    // static methods with several C++ object defaults. Keep primitive-only
                    // nonconstant defaults on the diagnostic path.
                    if (candidate.Parameters.empty()
                        && candidate.UniqueName.starts_with("__cflat_dflt_"))
                    {
                        // With no declaration of its own in the set, the wrapper is the ONLY way
                        // to call this member: its full arity names a type cflat cannot spell
                        // (torch::optim::Optimizer::step takes a std::function), so registration
                        // bound the shorter arity alone. Keep the diagnostic path only while a
                        // real declaration is present to serve the call.
                        bool hasClassDefault = false;
                        bool haveDeclaration = false;
                        for (const auto& other : candidates)
                            if (!other.UniqueName.starts_with("__cflat_dflt_"))
                            {
                                haveDeclaration = true;
                                for (size_t i = 0; i < other.DefaultArguments.size()
                                     && i < other.Parameters.size(); ++i)
                                    if (other.DefaultArguments[i].kind == "nonconst"
                                        && dataStructures.count(other.Parameters[i].TypeName) != 0)
                                        hasClassDefault = true;
                            }
                        if (haveDeclaration && !hasClassDefault) continue;
                    }
                    resolvedCandidate.emplace_back(candidateArguments, candidate);
                    // Native CFlat semantics: the first zero-argument-bindable candidate in
                    // registration order wins outright. Only C++ declarations and the generated
                    // default-argument wrappers need every candidate scored, because a class-typed
                    // default has to compete with its own zero-parameter wrapper.
                    if (!candidate.IsCxx
                        && !candidate.UniqueName.starts_with("__cflat_dflt_"))
                        break;
                }
            }
            else
            {
                auto matched = MatchFunction(candidateArguments, candidate.Parameters, false, true,
                                              &candidate.DefaultArguments);
                if (matched.size() > 0)
                {
                    resolvedCandidate.emplace_back(std::move(matched), candidate);
                }
            }
        }

        std::vector<FunctionSymbol> tiedCandidates;
        CxxPreferredOverload cxxPreferred;
        auto [matched, candidate] = ComputeOverloadFunction(resolvedCandidate, &tiedCandidates,
                                                            &cxxPreferred, nullptr,
                                                            reportNullPointerTemplateAmbiguity,
                                                            additionalCandidate != nullptr);
        const bool sharedExternalCTie = !tiedCandidates.empty()
            && tiedCandidates.front().Function != nullptr
            && std::all_of(tiedCandidates.begin(), tiedCandidates.end(), [&](const auto& tied) {
                return tied.External && !tied.IsCxx && tied.Function != nullptr
                    && tied.Function == tiedCandidates.front().Function;
            });
        if (candidate.Function == nullptr && sharedExternalCTie)
        {
            auto sameTypeAndValue = [](const TypeAndValue& left, const TypeAndValue& right) {
                return left.TypeName == right.TypeName && left.Pointer == right.Pointer
                    && left.ElemPointer == right.ElemPointer && left.PointerDepth == right.PointerDepth
                    && left.IsFunctionPointer == right.IsFunctionPointer && left.IsAlias == right.IsAlias
                    && left.IsMove == right.IsMove && left.IsRvalueRef == right.IsRvalueRef;
            };
            auto sameDeclaration = [&](const FunctionSymbol& left, const FunctionSymbol& right) {
                if (left.Function != right.Function || left.UniqueName != right.UniqueName
                    || left.SourceName != right.SourceName || left.Variadic != right.Variadic
                    || left.IsMethod != right.IsMethod
                    || !sameTypeAndValue(left.ReturnType, right.ReturnType)
                    || left.Parameters.size() != right.Parameters.size())
                    return false;
                for (size_t i = 0; i < left.Parameters.size(); ++i)
                    if (!sameTypeAndValue(left.Parameters[i], right.Parameters[i])) return false;
                return true;
            };
            auto firstTied = std::find_if(resolvedCandidate.begin(), resolvedCandidate.end(),
                [&](const auto& resolved) {
                    return std::any_of(tiedCandidates.begin(), tiedCandidates.end(),
                        [&](const auto& tied) { return sameDeclaration(resolved.second, tied); });
                });
            if (firstTied != resolvedCandidate.end())
            {
                matched = firstTied->first;
                candidate = firstTied->second;
                tiedCandidates.clear();
            }
        }
        if (candidate.Function == nullptr && tiedCandidates.empty() && !cxxPreferred.set
            && std::any_of(arguments.begin(), arguments.end(), [](const NamedVariable& arg) {
                return arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr
                    && arg.TypeAndValue.IsProvenDoublePointer();
            }))
        {
            std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> slotCandidates;
            std::vector<std::vector<NamedVariable>> slotCallArguments;
            for (const FunctionSymbol& slotCandidate : candidates)
            {
                if (!slotCandidate.IsCxx) continue;
                std::vector<NamedVariable> candidateArguments = cxxArguments;
                const bool hasImplicitReceiver = usesImplicitReceiver(slotCandidate);
                if (hasImplicitReceiver)
                    candidateArguments.insert(candidateArguments.begin(), *implicitReceiver);
                std::vector<std::string> argumentNames;
                argumentNames.reserve(candidateArguments.size());
                for (const NamedVariable& arg : candidateArguments)
                    argumentNames.push_back(arg.TypeAndValue.VariableName);
                const ArgumentBinding binding = ComputeArgumentPositions(
                    argumentNames, slotCandidate.Parameters, slotCandidate.Variadic, 0,
                    &slotCandidate.DefaultArguments);
                if (!binding.Ok) continue;
                bool hasSlotArgument = false;
                for (size_t i = 0; i < candidateArguments.size(); ++i)
                {
                    NamedVariable& arg = candidateArguments[i];
                    if (!arg.IsCxxAddressOfPointerValue || arg.Storage != nullptr
                        || !arg.TypeAndValue.IsProvenDoublePointer() || arg.Primary == nullptr
                        || !arg.Primary->getType()->isPointerTy() || binding.PosMap[i] < 0
                        || static_cast<size_t>(binding.PosMap[i]) >= slotCandidate.Parameters.size())
                        continue;
                    const TypeAndValue& param = slotCandidate.Parameters[binding.PosMap[i]];
                    if (arg.IsCxxConstPointerSlot()
                        && param.IsCxxRefToPointer && !param.CxxConstRef() && !param.IsRvalueRef
                        && param.TypeName == arg.TypeAndValue.TypeName)
                    {
                        const std::string sourceName = !arg.CallerName.empty()
                            ? arg.CallerName : arg.TypeAndValue.VariableName;
                        LogError(CxxConstPointerArgumentError(i + 1, sourceName,
                            param.VariableName));
                    }
                    if (!param.IsCxxRefToPointer || param.CxxConstRef() || param.IsRvalueRef
                        || param.TypeName != arg.TypeAndValue.TypeName)
                        continue;
                    if (arg.IsCxxConstPointerSlot()) continue;
                    arg.TypeAndValue.ElemPointer = false;
                    arg.TypeAndValue.PointerDepth = 1;
                    arg.Storage = arg.Primary;
                    arg.Primary = nullptr;
                    arg.BaseType = GetType(arg.TypeAndValue);
                    arg.IsRvalue = false;
                    arg.IsCxxAddressOfPointerValue = false;
                    hasSlotArgument = true;
                }
                if (!hasSlotArgument) continue;
                auto slotMatchedArgs = MatchFunction(candidateArguments,
                    slotCandidate.Parameters, slotCandidate.Variadic, true,
                    &slotCandidate.DefaultArguments);
                if (slotMatchedArgs.empty()) continue;
                std::vector<NamedVariable> callArguments = candidateArguments;
                if (hasImplicitReceiver) callArguments.erase(callArguments.begin());
                slotCallArguments.push_back(std::move(callArguments));
                slotCandidates.emplace_back(std::move(slotMatchedArgs), slotCandidate);
            }
            if (!slotCandidates.empty())
            {
                std::vector<FunctionSymbol> slotTied;
                CxxPreferredOverload slotPreferred;
                auto [slotMatched, slotCandidate] = ComputeOverloadFunction(
                    slotCandidates, &slotTied, &slotPreferred);
                if (slotCandidate.Function != nullptr && slotTied.empty() && !slotPreferred.set)
                {
                    for (size_t i = 0; i < slotCandidates.size(); ++i)
                        if (slotCandidates[i].second.UniqueName == slotCandidate.UniqueName)
                        {
                            arguments = std::move(slotCallArguments[i]);
                            break;
                        }
                    resolvedCandidate = std::move(slotCandidates);
                    matched = std::move(slotMatched);
                    candidate = std::move(slotCandidate);
                    tiedCandidates.clear();
                    cxxPreferred = {};
                }
            }
        }
        // Re-rank a native set with one-arg ctor conversions when nothing matched or a variadic won.
        // Each converted argument is built as the spelled `T(u)`.
        std::vector<FunctionSymbol> nativeConversionTies;
        const std::string_view bareCallee = std::string_view(functionName).substr(
            functionName.rfind('.') == std::string::npos ? 0 : functionName.rfind('.') + 1);
        const bool operatorCallee = bareCallee.starts_with("operator")
            && (bareCallee.size() == 8
                || !(std::isalnum(static_cast<unsigned char>(bareCallee[8])) || bareCallee[8] == '_'));
        const bool selectedNativeVariadicTail = candidate.Function != nullptr && candidate.Variadic
            && !candidate.IsCInteropDeclaration && matched.size() > candidate.Parameters.size()
            && std::none_of(candidates.begin(), candidates.end(),
                            [](const FunctionSymbol& c) { return c.IsCInteropDeclaration; });
        if ((candidate.Function == nullptr || selectedNativeVariadicTail)
            && tiedCandidates.empty() && !cxxPreferred.set
            && additionalCandidate == nullptr && !resolvedCandidate.empty() && !operatorCallee
            && std::none_of(candidates.begin(), candidates.end(),
                            [](const FunctionSymbol& c) { return c.IsCxx; })
            && std::any_of(resolvedCandidate.begin(), resolvedCandidate.end(),
                [&](const auto& pair) {
                    return std::any_of(pair.second.Parameters.begin(), pair.second.Parameters.end(),
                        [&](const TypeAndValue& p) {
                            return !p.Pointer && !p.IsAlias && HasNativeConvertingCtorCandidate(p.TypeName);
                        });
                }))
        {
            std::vector<FunctionSymbol> converting;
            CxxPreferredOverload unusedPreferred;
            std::pair<std::vector<NamedVariable>, FunctionSymbol> conversionPick;
            {
                struct Restore { bool& flag; bool saved; ~Restore() { flag = saved; } }
                    restore{ nativeConvertingCtorArgs_, std::exchange(nativeConvertingCtorArgs_, true) };
                conversionPick = ComputeOverloadFunction(resolvedCandidate, &converting,
                                                         &unusedPreferred, nullptr,
                                                         reportNullPointerTemplateAmbiguity, false);
            }
            if (!converting.empty())
                nativeConversionTies = std::move(converting);
            else if (conversionPick.second.Function != nullptr)
            {
                std::vector<size_t> positions;
                const FunctionSymbol& picked = conversionPick.second;
                for (size_t i = 0; i < conversionPick.first.size() && i < picked.Parameters.size(); ++i)
                    if (!(picked.IsMethod && i == 0)
                        && NativeConvertingCtorArgument(conversionPick.first[i], picked.Parameters[i]))
                        positions.push_back(i);
                if (!positions.empty())
                {
                    matched = std::move(conversionPick.first);
                    candidate = picked;
                    for (size_t i : positions)
                        if (ConvertThroughNativeConvertingCtor(matched[i], candidate.Parameters[i])
                            != CxxConvertingCtorResult::Converted)
                            return nullptr;
                }
            }
        }
        for (const NamedVariable& arg : matched)
            if (arg.TypeAndValue.Pointer && !arg.TypeAndValue.IsArrayView
                && !arg.TypeAndValue.IsFunctionPointer && arg.Storage != nullptr)
                MarkArrayViewFieldRootAliased(arg.Storage);

        if (!candidate.IsCxx)
            if (const auto* required = ArrayViewCountParameters(candidate.UniqueName))
                for (size_t index : *required)
                {
                    if (index >= matched.size() || index >= candidate.Parameters.size()
                        || !candidate.Parameters[index].IsArrayView)
                        continue;
                    RequireKnownArrayViewCount(matched[index],
                        candidate.Parameters[index].VariableName.empty()
                            ? std::to_string(index + 1) : candidate.Parameters[index].VariableName,
                        shownFunctionName, receiverCallSite);
                }
        const std::string inheritedOwner = matched.empty() ? std::string()
            : CxxInheritedMemberOwner(matched.front().TypeAndValue.TypeName, candidate);
        if (!inheritedOwner.empty()
            && CxxBaseSubobjectCount(matched.front().TypeAndValue.TypeName, inheritedOwner) > 1)
        {
            const auto ranks = RankCxxConversionSequences(matched, candidate);
            if (!ranks.empty() && ranks.front().toClass == inheritedOwner
                && ranks.front().rank == kCxxNonViableRank)
                LogError(std::format(
                    "ambiguous base conversion from '{}' to base class '{}' while calling '{}'",
                    DisplayCxxClassName(matched.front().TypeAndValue.TypeName),
                    DisplayCxxClassName(inheritedOwner), shownFunctionName));
        }
        // C ABI `extern` definition with a CFlat body: the callee destroys its owning by-value
        // params, so every such param takes the argument over like a declared `move` param.
        if (candidate.External && candidate.HasCFlatBody)
            for (auto& param : candidate.Parameters)
                if (CFlatExternOwnsByValueParam(param))
                    param.IsMove = true;

        // Deleted C++ declarations remain in the candidate set so their rank can make the
        // call ill-formed. Reject only after clang-compatible overload selection has chosen one.
        if (candidate.IsCxx && candidate.IsDeleted)
        {
            const size_t separator = candidate.SourceName.rfind('.');
            const std::string name = candidate.SourceName.substr(
                separator == std::string::npos ? 0 : separator + 1);
            if (name.starts_with("operator ") && !candidate.Parameters.empty())
                LogError("clang: static_cast from '"
                         + DisplayCxxClassName(candidate.Parameters.front().TypeName)
                         + "' to '" + candidate.ReturnType.TypeName
                         + "' uses deleted function");
            if (name.starts_with("operator") && name.size() > 8)
                LogError("clang: overload resolution selected deleted operator '"
                         + name.substr(8) + "'");
            if (candidate.IsMethod && (candidate.IsCxxTemplateSpecialization
                                       || resolvedCandidate.size() > 1))
                LogError("clang: call to deleted member function '"
                         + StripCxxConstTwin(shownFunctionName) + "'");
            if (candidate.IsCxxTemplateSpecialization || resolvedCandidate.size() > 1)
                LogError("clang: call to deleted function '" + name + "'");
            LogError("clang: attempt to use a deleted function");
        }

        if (candidate.IsCxx && candidate.Function != nullptr && tiedCandidates.empty()
            && !cxxPreferred.set)
            if (std::string error = CheckCxxDemand(candidate.Function->getName().str());
                !error.empty())
            {
                // Clang's text keeps its "clang: " form on every path, including a body an
                // earlier probe already failed (the relay below and this report read the same).
                if (!error.starts_with("clang: ")) error = "clang: " + error;
                // R4: the retry only sharpens the refusal (e.g. an rvalue sibling asking for
                // `move`); if it silently binds another overload, report the winner's body error.
                RefuseCxxDemandMember(candidate.Function->getName().str(), error);
                auto saved = std::exchange(cxxDemandRefusalRelay_,
                                           std::pair{functionName, error});
                llvm::Value* retried = CreateOverloadedFunctionCall(functionName, arguments,
                    forceRoot, displayName, cxxMemberReceiver, postfixMemberCall,
                    enclosingFunctionName, false, nullptr, implicitReceiver,
                    lexicalAggregateScopes);
                cxxDemandRefusalRelay_ = std::move(saved);
                // EmitError does not return: reaching here means the retry bound a sibling.
                LogError(error);
                return retried;
            }

        // A C++ reference-returning operator carries its referent address until the consumer is
        // known. For a selected by-value C++ parameter, pass the loaded class value with its
        // source address so the ordinary copy path can construct the argument.
        if (candidate.IsCxx)
            for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
            {
                auto& argument = matched[i];
                const auto& parameter = candidate.Parameters[i];
                if (argument.CxxRefValueType == nullptr || argument.Primary == nullptr
                    || !argument.Primary->getType()->isPointerTy()
                    || parameter.TypeName != argument.TypeAndValue.TypeName
                    || parameter.Pointer || parameter.IsAlias || parameter.IsRvalueRef)
                    continue;
                argument.Storage = argument.Primary;
                argument.BaseType = argument.CxxRefValueType;
                argument.Primary = CreateLoad(argument.CxxRefValueType, argument.Storage);
                argument.CxxRefValueType = nullptr;
                argument.TypeAndValue.IsAlias = false;
                argument.IsRvalue = false;
            }

        auto spellCandidate = [&](const FunctionSymbol& candidate) {
            // A default-argument wrapper shows the C++ declaration it forwards to, with its defaults.
            FunctionSymbol shown = candidate;
            const bool wrapperShape = candidate.UniqueName.starts_with("__cflat_dflt_");
            if (wrapperShape)
                if (auto request = cxxDefaultWrapperRequests_.find(candidate.UniqueName);
                    request != cxxDefaultWrapperRequests_.end())
                    if (const FunctionSymbol* s = FindFunctionSymbolByUniqueName(request->second.linkage))
                        shown = *s;
            const FunctionSymbol& c = shown;
            std::string paramList;
            for (size_t i = 0; i < c.Parameters.size(); i++)
            {
                const auto& p = c.Parameters[i];
                if (i == 0 && c.IsMethod
                    && (p.VariableName.ends_with("__") || (c.IsCxx && p.VariableName == "this")))
                    continue;   // the implicit 'this'
                std::string spelled = SpellType(*this, p);
                // A C++ scalar by-value parameter shows its C++ spelling (unsigned int), not u32.
                static const std::set<std::string> cflatScalarNames = {
                    "bool", "char", "i8", "u8", "short", "i16", "u16", "int", "i32", "uint", "u32",
                    "long", "i64", "ulong", "u64", "float", "double" };
                if (c.IsCxx && !p.Pointer && !p.IsAlias && !p.IsRvalueRef && cflatScalarNames.count(p.TypeName) != 0)
                    if (std::string cxxScalar; CxxSpellingForCflatType(p.TypeName, cxxScalar))
                        spelled = cxxScalar;
                const bool defaulted = i < c.DefaultArguments.size()
                    && !c.DefaultArguments[i].kind.empty();
                // A free C++ function's reference parameter keeps its declared spelling.
                if (c.IsCxx && !c.IsMethod && (p.IsAlias || p.IsRvalueRef))
                    if (std::string declared = CxxReferenceParameterSpelling(c, i); !declared.empty())
                        spelled = declared;
                // So does any C++ `T (&)[N]` or `T *const &`: both map to a bare pointer, which is
                // exactly what they do not mean.
                if (c.IsCxx && (CxxArrayReferenceSpelling(c, i) || p.IsCxxRefToPointer))
                    if (std::string declared = CxxReferenceParameterSpelling(c, i); !declared.empty())
                        spelled = declared;
                // A C++ method's class reference shows its '&' (the declared spelling is not reachable here).
                if (c.IsCxx && c.IsMethod && (p.IsAlias || p.IsRvalueRef) && !p.IsCxxRefToPointer
                    && !p.ElemPointer && IsCxxRecord(p.TypeName))
                    spelled = std::string(p.CxxConstRef() ? "const " : "") + p.TypeName
                        + (p.IsRvalueRef ? " &&" : " &");
                if (spelled.empty())
                    spelled = p.TypeName + PointerStars(p);
                // A C++ pointer-to-const parameter shows its const: it may be all that differs.
                if (c.IsCxx && p.Pointer && !p.IsAlias && !p.IsRvalueRef && !spelled.starts_with("const ")
                    && CxxReferenceParameterSpelling(c, i).starts_with("const "))
                    spelled = "const " + spelled;
                // Last, so the marker follows the reference and every other spelling adjustment.
                if (defaulted) spelled += " = ...";
                paramList += (paramList.empty() ? "" : ", ") + spelled;
            }
            if (c.Variadic)
                paramList += paramList.empty() ? "..." : ", ...";
            const std::string name = displayName.empty()
                ? StripCxxConstTwin(c.SourceName.empty() ? shownFunctionName : c.SourceName)
                : displayName;
            return std::format("{}({})", name, paramList);
        };

        // Point 5: two converting paths of equal rank; the spelled conversion picks one.
        if (!nativeConversionTies.empty())
        {
            std::string candidateList;
            for (const auto& c : nativeConversionTies)
                candidateList += (candidateList.empty() ? "" : ", ") + spellCandidate(c);
            LogErrorMessage("ambiguous call to '{}': the arguments reach more than one candidate "
                            "through converting constructors of equal rank: {}. Spell the "
                            "conversion out, e.g. 'T(<argument>)' for the parameter type you mean.",
                            { shownFunctionName, candidateList });
            return nullptr;
        }
        // C++ would call a candidate CFlat's call rules refuse: name it and the refused conversion.
        if (cxxPreferred.set)
        {
            LogErrorMessage("call to '{}' resolves in C++ to {}, which needs a conversion CFlat does not "
                            "make implicitly at argument {} ('{}' to '{}'); cast that argument to call it, "
                            "or cast to match {}.",
                            { shownFunctionName, spellCandidate(cxxPreferred.preferred),
                              std::to_string(cxxPreferred.argument), cxxPreferred.from, cxxPreferred.to,
                              spellCandidate(cxxPreferred.picked) });
            return nullptr;
        }

        // A tie only integer identity could have decided is ambiguous (ruling 2026-09-10).
        if (!tiedCandidates.empty())
        {
            bool cvMemberAmbiguity = false;
            if (!shownFunctionName.starts_with("operator")
                && std::all_of(tiedCandidates.begin(), tiedCandidates.end(), [](const auto& tied) {
                    return tied.IsCxx && tied.IsMethod
                        && !tied.SourceName.starts_with("operator");
                }))
                for (size_t i = 0; i < tiedCandidates.size() && !cvMemberAmbiguity; ++i)
                    for (size_t j = i + 1; j < tiedCandidates.size(); ++j)
                    {
                        const int leftCv = (tiedCandidates[i].CxxConst ? 1 : 0)
                            | (tiedCandidates[i].CxxVolatile ? 2 : 0);
                        const int rightCv = (tiedCandidates[j].CxxConst ? 1 : 0)
                            | (tiedCandidates[j].CxxVolatile ? 2 : 0);
                        const int sharedCv = leftCv & rightCv;
                        if (sharedCv != leftCv && sharedCv != rightCv)
                        {
                            cvMemberAmbiguity = true;
                            break;
                        }
                    }
            if (cvMemberAmbiguity)
                LogError("clang: call to member function '"
                         + StripCxxConstTwin(shownFunctionName) + "' is ambiguous");
            std::string candidateList;
            std::set<std::string> spellings;
            std::set<std::string> withoutConst;
            for (const auto& c : tiedCandidates)
            {
                std::string spelled = spellCandidate(c);
                candidateList += (candidateList.empty() ? "" : ", ") + spelled;
                spellings.insert(spelled);
                for (size_t at; (at = spelled.find("const ")) != std::string::npos;)
                    spelled.erase(at, 6);
                withoutConst.insert(spelled);
            }
            // Candidates that differ only in const: CFlat has no const argument to cast to.
            if (withoutConst.size() == 1 && spellings.size() > 1)
            {
                LogErrorMessage("ambiguous call to '{}': no candidate ranks better than the others: {}. "
                                "They differ only in const, which a CFlat argument does not carry; "
                                "call it through a C++ helper that picks one.",
                                { shownFunctionName, candidateList });
                return nullptr;
            }
            LogErrorMessage("ambiguous call to '{}': no candidate ranks better than the others: {}. "
                            "Cast the argument to the parameter type you mean.",
                            { shownFunctionName, candidateList });
            return nullptr;
        }

        if (candidate.IsCxx && candidate.Function != nullptr)
        {
            const size_t sourceDot = candidate.SourceName.rfind('.');
            const std::string memberName = candidate.SourceName.substr(
                sourceDot == std::string::npos ? 0 : sourceDot + 1);
            auto rejectAmbiguousMember = [&](const std::string& receiverType) {
                return RejectAmbiguousCxxMemberLookup(receiverType, memberName);
            };
            // Access is the SELECTED overload's: a public sibling in a mixed-access set must not
            // launder a protected or private overload the call actually binds (clang's rule).
            if (candidate.IsMethod)
            {
                const NamedVariable* receiver = implicitReceiver;
                if (receiver == nullptr && !arguments.empty()) receiver = &arguments.front();
                std::string receiverType = receiver == nullptr
                    ? std::string() : receiver->TypeAndValue.TypeName;
                if (receiverType.empty() && !candidate.Parameters.empty())
                    receiverType = candidate.Parameters.front().TypeName;
                if (IsCxxRecord(receiverType) && rejectAmbiguousMember(receiverType))
                    return nullptr;

                if (!arguments.empty()
                    && IsCxxRecord(arguments.front().TypeAndValue.TypeName))
                {
                    const auto& accessReceiver = arguments.front();
                    const std::string accessReceiverType = accessReceiver.TypeAndValue.TypeName;
                    std::set<std::string> visited;
                    const int selectedAccess = CxxSelectedMethodAccess(
                        accessReceiverType, candidate.UniqueName, visited);
                    if (selectedAccess == cflat_cinterop::AccessPrivate
                        || (selectedAccess == cflat_cinterop::AccessProtected
                            && !CxxProtectedAccessAllowed(accessReceiverType,
                                accessReceiver.CallerName == "this" && accessReceiver.FieldName.empty())))
                    {
                        LogErrorMessage("member '{}' of C++ class '{}' is {}",
                            { memberName, DisplayCxxClassName(accessReceiverType),
                              selectedAccess == cflat_cinterop::AccessPrivate ? "private" : "protected" });
                        return nullptr;
                    }
                }
            }
            else
            {
                // Static selections re-enter as Owner.member after the object argument is dropped;
                // a bare call inside a [cpp] struct method looks up in the enclosing record.
                const size_t callDot = functionNameIn.rfind('.');
                std::string staticOwner = callDot == std::string::npos
                    ? std::string() : functionNameIn.substr(0, callDot);
                if (!IsCxxRecord(staticOwner) && implicitReceiver != nullptr)
                    staticOwner = implicitReceiver->TypeAndValue.TypeName;
                if (IsCxxRecord(staticOwner) && IsCxxStaticMethod(staticOwner, memberName)
                    && rejectAmbiguousMember(staticOwner))
                    return nullptr;
            }
            if (memberName.starts_with("operator") && !arguments.empty())
            {
                bool instanceTemplateWrapper = false;
                if (!candidate.IsMethod)
                    if (auto signatures = cxxFunctionSignatures_.find(candidate.SourceName);
                        signatures != cxxFunctionSignatures_.end())
                        for (const auto& raw : signatures->second)
                            if (raw.isInstanceTemplateWrapper
                                && raw.linkageName == candidate.UniqueName)
                            {
                                instanceTemplateWrapper = true;
                                break;
                            }
                if (candidate.IsMethod || instanceTemplateWrapper)
                {
                    std::string receiverType = arguments.front().TypeAndValue.TypeName;
                    if (receiverType.empty() && !candidate.Parameters.empty())
                        receiverType = candidate.Parameters.front().TypeName;
                    const auto& receiver = arguments.front();
                    if (IsCxxRecord(receiverType)
                        && RejectInaccessibleCxxMember(
                            receiverType, memberName,
                            receiver.CallerName == "this" && receiver.FieldName.empty(),
                            false, true))
                        return nullptr;
                }
            }
        }

        RejectFailedCxxDefaultCandidate(candidate, arguments.size());

        // The picked C++ candidate reaches a class parameter through a conversion operator and a
        // converting constructor that bind equally well: C++ refuses the conversion itself.
        if (candidate.IsCxx && !matched.empty())
        {
            const auto ranks = RankCxxConversionSequences(matched, candidate);
            for (size_t i = 0; i < ranks.size(); ++i)
                if (ranks[i].rank == 3 && ranks[i].userFunction.empty()
                    && ranks[i].ambiguousOperators.size() == 2)
                {
                    TypeAndValue source;
                    source.TypeName = matched[i].TypeAndValue.TypeName;
                    std::string sourceDisplay = SpellType(*this, source);
                    TypeAndValue target;   // the class itself, a const T& referent included
                    target.TypeName = candidate.Parameters[i].TypeName;
                    std::string targetDisplay = SpellType(*this, target);
                    LogErrorMessage("conversion from '{}' to '{}' is ambiguous: '{}' and '{}' bind the "
                                    "argument equally well. Call one of them explicitly.",
                                    { sourceDisplay.empty() ? source.TypeName : sourceDisplay,
                                      targetDisplay.empty() ? candidate.Parameters[i].TypeName : targetDisplay,
                                      ranks[i].ambiguousOperators[0], ranks[i].ambiguousOperators[1] });
                    return nullptr;
                }
        }

        // Blame a deleted copy at a T&& parameter only when a refused const T& sibling shows the
        // lvalue needed that copy; a lone T&& parameter keeps the rvalue-reference message.
        auto refusedCopySinkAt = [&](const std::vector<NamedVariable>& args, size_t index,
                                     std::string& cause) {
            if (cxxMemberReceiver.empty() || index == 0 || args.empty()
                || args.front().TypeAndValue.TypeName != cxxMemberReceiver)
                return false;
            const size_t dot = functionName.rfind('.');
            const std::string bare = dot == std::string::npos ? functionName
                                                              : functionName.substr(dot + 1);
            const std::vector<NamedVariable> userArgs(args.begin() + 1, args.end());
            size_t sinkIndex = 0;
            std::string sinkParam, sinkCause;
            bool refusedRvalue = false;
            // Any unbound const T& sibling counts: a bound one would have taken the lvalue.
            const bool found = FindRefusedCxxCopySink(cxxMemberReceiver, bare, userArgs,
                sinkIndex, sinkParam, sinkCause, refusedRvalue, /*requireRefusal*/ false);
            if (found && sinkIndex + 1 == index) cause = std::move(sinkCause);
            return found && sinkIndex + 1 == index;
        };
        // An unbound const T& sibling refused for its own reason: that reason explains why the
        // lvalue found only the T&& overload.
        auto refusedConstRefSibling = [&](const std::vector<NamedVariable>& args, size_t index) {
            std::string text;
            if (cxxMemberReceiver.empty() || index == 0 || index >= args.size()
                || args.front().TypeAndValue.TypeName != cxxMemberReceiver)
                return text;
            auto record = cxxRecordEntries_.find(cxxMemberReceiver);
            std::string spelling;
            if (record == cxxRecordEntries_.end()
                || !CxxSpellingForCflatType(args[index].TypeAndValue.TypeName, spelling))
                return text;
            const size_t dot = functionName.rfind('.');
            const std::string bare = dot == std::string::npos ? functionName
                                                              : functionName.substr(dot + 1);
            for (const auto& member : record->second.members)
                if (member.name == bare && !member.bindRefusal.empty()
                    && !member.refusalCause.starts_with("clang reported an error inside the body")
                    && member.paramTypes.size() == args.size()
                    && member.paramTypes[index] == "const " + spelling + " &")
                    return std::format("member '{}' of C++ class '{}' {}", bare,
                                       DisplayCxxClassName(cxxMemberReceiver), member.bindRefusal);
            return text;
        };
        if (candidate.Function == nullptr)
        {
            std::optional<std::pair<std::string, std::string>> deferredRvalueRef;
            if (candidates.empty() && !cxxMemberReceiver.empty())
                if (auto info = cxxClasses_.find(cxxMemberReceiver); info != cxxClasses_.end())
                    if (auto refusal = info->second.refusedMembers.find(bareMemberName);
                        refusal != info->second.refusedMembers.end())
                    {
                        if (refusal->second == "is deleted")
                            LogError("clang: attempt to use a deleted function");
                        LogError(std::format("member '{}' of C++ class '{}' {}", bareMemberName,
                            DisplayCxxClassName(cxxMemberReceiver), refusal->second));
                    }
            for (const auto& c : candidates)
            {
                const bool arityFits = c.Variadic ? arguments.size() >= c.Parameters.size()
                                                  : arguments.size() == c.Parameters.size();
                if (!c.IsCxx || !arityFits) continue;
                for (size_t i = 0; i < arguments.size() && i < c.Parameters.size(); ++i)
                    if (CxxRvalueReferenceDropsObjectCv(c, i, arguments[i]))
                    {
                        const std::string type = DisplayCxxClassName(c.Parameters[i].TypeName);
                        const std::string source = DisplayCxxClassName(
                            arguments[i].TypeAndValue.TypeName);
                        LogError(std::format(
                            "binding reference of type '{}' to value of type 'const {}' discards qualifiers",
                            type, source));
                    }
                    else if (candidates.size() == 1 && CxxScalarReferenceDropsConst(c, i, arguments[i]))
                    {
                        TypeAndValue referentType = ScalarArgumentReferent(c.Parameters[i]);
                        referentType.DropCxxRef();
                        referentType.IsAlias = false;
                        const std::string referent = SpellType(*this, referentType);
                        LogErrorMessage("argument {} of '{}': the const '{}' value cannot bind the non-const "
                                        "reference parameter '{}' of type '{}&' (clang: binding drops 'const' "
                                        "qualifier); pass a mutable '{}' or a copy.",
                                        { std::to_string(c.IsMethod || c.UniqueName.starts_with("__cflat_ctor_")
                                                         ? i : i + 1),
                                          shownFunctionName, referent,
                                          c.Parameters[i].VariableName, referent, referent });
                        return nullptr;
                    }
                    else if (CxxLvalueReferenceDropsObjectCv(c, i, arguments[i]))
                        RejectCxxConstLvalueReferenceBinding(c.Parameters[i], arguments[i]);
                for (size_t i = 0; i < arguments.size() && i < c.Parameters.size(); ++i)
                {
                    const auto& param = c.Parameters[i];
                    if (!IsCxxReferenceParameter(c, i)) continue;
                    const std::string referenceSpelling = CxxReferenceParameterSpelling(c, i);
                    if (param.IsCxxRefToPointer && !param.IsRvalueRef
                        && !CxxParamIsConstPointerReference(referenceSpelling, param)
                        && IsCxxFixedArrayArgument(arguments[i]))
                        LogError(std::format(
                            "argument '{}' of '{}' is an array and cannot bind to a non-const lvalue reference to a pointer; pass a pointer lvalue",
                            param.VariableName, shownFunctionName));
                    if (!CxxReferenceArgumentMatches(param, arguments[i])) continue;
                    const bool rvalue = IsCxxRvalueReferenceArgument(arguments[i]);
                    if (param.IsRvalueRef && !rvalue && IsCopyDeletedCxxLvalue(arguments[i]))
                    {
                        const std::string sibling = refusedConstRefSibling(arguments, i);
                        std::string cause;
                        if (refusedCopySinkAt(arguments, i, cause))
                        {
                            std::string message = CxxDeletedCopyMessage(arguments[i],
                                param.VariableName, shownFunctionName, /*moveRemedy*/ true);
                            const std::string causeLine = CxxFirstDiagnosticLine(cause);
                            if (!causeLine.empty()) message += std::format(" (clang: {})", causeLine);
                            LogError(message);
                        }
                        else if (!sibling.empty())
                            LogError(sibling);
                    }
                    // An explicit converting ctor is the refusal, not the argument's category.
                    if (param.IsRvalueRef && !rvalue)
                    {
                        std::string block = DescribeCxxImplicitArgumentBlock(arguments[i], param, false);
                        if (block.empty()) block = CxxRvalueRefBindRefusal(arguments[i], param);
                        if (!block.empty())
                            LogError(std::format("argument {} of '{}': {}", i, shownFunctionName, block));
                        else if (!deferredRvalueRef)
                            // Only a refusal if no conversion binds the argument: a `T&&`
                            // sibling is not viable for an lvalue, so clang may pick a conversion.
                            deferredRvalueRef = std::pair{ param.VariableName, shownFunctionName };
                    }
                    // A bitfield has no address: a non-const lvalue reference never binds it (clang).
                    if (param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef()
                        && arguments[i].BitfieldStorage != nullptr)
                        LogErrorMessage("parameter '{}' of '{}' is a non-const reference and cannot bind "
                                        "a bitfield", { param.VariableName, shownFunctionName });
                    if (param.IsAlias && !param.IsRvalueRef && !param.CxxConstRef() && rvalue)
                        LogErrorMessage(
                            "parameter '{}' of '{}' is a non-const lvalue reference and cannot bind an rvalue; pass an lvalue",
                            { param.VariableName, shownFunctionName });
                }
            }
            // MatchFunction intentionally keeps a ref-qualified candidate visible so the
            // diagnostic can distinguish a receiver-category error from an argument mismatch.
            if (!arguments.empty())
            {
                std::string receiverType = arguments.front().TypeAndValue.TypeName;
                if (receiverType.empty() && arguments.front().BaseType)
                    if (auto* receiverStruct = llvm::dyn_cast<llvm::StructType>(
                            arguments.front().BaseType))
                        receiverType = receiverStruct->getName().str();
                bool hasReceiverRefMismatch = false;
                bool hasReceiverCompatible = false;
                int rejectedRefQualifier = cflat_cinterop::CxxRefQualifierNone;
                for (const auto& c : candidates)
                {
                    if (!c.IsCxx || !c.IsMethod || c.Parameters.empty()
                        || c.Parameters[0].TypeName != receiverType)
                        continue;
                    const bool matches = CxxImplicitObjectRefBinds(IsCxxObjectRvalue(arguments.front()), c);
                    if (matches) hasReceiverCompatible = true;
                    else
                    {
                        hasReceiverRefMismatch = true;
                        rejectedRefQualifier = c.CxxRefQualifier;
                    }
                }
                if (hasReceiverRefMismatch && !hasReceiverCompatible)
                {
                    const char* qualifier = rejectedRefQualifier
                        == cflat_cinterop::CxxRefQualifierLValue ? "&" : "&&";
                    const char* category = IsCxxObjectRvalue(arguments.front())
                        ? "rvalue" : "lvalue";
                    LogRawError(std::format(
                        "C++ member '{}' is {}-qualified and cannot be called on an {} receiver",
                        shownFunctionName, qualifier, category));
                    return nullptr;
                }
            }
            if (TryBindCxxImplicitArgumentConversions(functionName, arguments))
                return CreateOverloadedFunctionCall(StripCxxConstTwin(functionName), inputArguments,
                                                    forceRoot, displayName, cxxMemberReceiver,
                                                    postfixMemberCall, enclosingFunctionName,
                                                    allowOperatorAliasReturnStringTemp,
                                                    operatorReceiverStorage,
                                                    implicitReceiver, lexicalAggregateScopes);
            implicitConversionRefusal = std::move(cxxImplicitConversionRefusal_);
            cxxImplicitConversionRefusal_.clear();
            if (deferredRvalueRef)
                LogErrorMessage(
                    "parameter '{}' of '{}' is an rvalue reference; pass 'move <arg>' or a temporary",
                    { deferredRvalueRef->first, deferredRvalueRef->second });
            for (const auto& failed : candidates)
            {
                if (failed.IsCxx) continue;
                for (size_t i = 0; i < arguments.size() && i < failed.Parameters.size(); ++i)
                {
                    const auto& arg = arguments[i];
                    const auto& param = failed.Parameters[i];
                    if (!param.IsArrayView || param.IsMove || param.IsUnique
                        || param.IsOwningSink || !IsCxxRecord(arg.TypeAndValue.TypeName))
                        continue;
                    const std::string element = SpellType(*this,
                        TypeAndValue{ .TypeName = param.TypeName });
                    const std::string container = SpellType(*this, arg.TypeAndValue);
                    LogError(std::format(
                        "cannot pass C++ class '{}' to array-view parameter '{}' of '{}': "
                        "contiguous view decay requires public data() and size(); data() must "
                        "return exactly '{}*' or 'const {}*'",
                        container, param.VariableName, shownFunctionName, element, element));
                }
            }
            /*
             * `obj.name(...)` on a C++ class that has no member `name` at all. Every candidate here
             * came from CFlat's own overload table by name only - core's atomic<T> load/store were
             * printed for std.atomic<int> - so report the C++ class's member set instead. A real
             * UFCS/extension call is exempt: one of its candidates takes the receiver type itself.
             */
            const size_t receiverMemberDot = functionName.rfind('.');
            // A receiver-cv twin group name rebinds refusals recorded under the member name.
            const std::string bareMemberName = StripCxxConstTwin(
                receiverMemberDot == std::string::npos
                    ? functionName : functionName.substr(receiverMemberDot + 1));
            // A bound overload hides a refused sibling whose signature type no request had
            // registered yet (set::insert returning pair<iterator, bool>). Retry that bind once.
            // An operator call (`d[1]`, `a + b`) names no receiver, yet a member operator of the
            // left operand's C++ class may have been refused the same way; retry that bind too.
            std::string retryReceiver = cxxMemberReceiver;
            if (retryReceiver.empty() && bareMemberName.starts_with("operator")
                && !arguments.empty() && !arguments.front().TypeAndValue.ElemPointer)
                retryReceiver = arguments.front().TypeAndValue.TypeName;
            if (!retryReceiver.empty() && GetCxxClassInfo(retryReceiver) != nullptr)
            {
                const std::string retryKey = retryReceiver + "." + bareMemberName;
                if (cxxOverloadRebindInFlight_.insert(retryKey).second)
                {
                    llvm::Value* retried = nullptr;
                    const bool rebound = TryBindRefusedCxxMember(retryReceiver, bareMemberName);
                    if (rebound)
                        retried = CreateOverloadedFunctionCall(StripCxxConstTwin(functionName),
                                                               inputArguments, forceRoot,
                                                               displayName, cxxMemberReceiver,
                                                               postfixMemberCall,
                                                               enclosingFunctionName,
                                                               allowOperatorAliasReturnStringTemp,
                                                               operatorReceiverStorage,
                                                               implicitReceiver,
                                                               lexicalAggregateScopes);
                    cxxOverloadRebindInFlight_.erase(retryKey);
                    if (rebound) return retried;
                }
            }
            if (!cxxMemberReceiver.empty() && GetCxxClassInfo(cxxMemberReceiver) != nullptr
                && !CxxClassHasMemberNamed(cxxMemberReceiver, bareMemberName)
                && std::none_of(candidates.begin(), candidates.end(), [&](const auto& c) {
                       return !c.Parameters.empty()
                           && c.Parameters[0].TypeName == cxxMemberReceiver;
                   }))
            {
                std::set<std::string> names, visited;
                CollectCxxMemberNames(cxxMemberReceiver, names, visited);
                // A library's own reserved names (libc++ writes 27 of them on vector) drown the
                // list; keep them out unless the call itself asked for one.
                const bool wantsReserved = bareMemberName.starts_with("__");
                std::string bound;
                size_t hidden = 0;
                for (const auto& name : names)
                {
                    if (name == "__ctor" || name == "__dtor") continue;
                    if (!wantsReserved && name.starts_with("__")) { ++hidden; continue; }
                    bound += (bound.empty() ? "" : ", ") + name;
                }
                if (bound.empty()) bound = "none";
                if (hidden != 0)
                    bound += std::format(" (plus {} reserved name(s) starting with '__')", hidden);
                TypeAndValue receiverType;
                receiverType.TypeName = cxxMemberReceiver;
                const std::string shownReceiver = DisplayCxxClassName(cxxMemberReceiver);
                LogRawError(std::format("C++ class '{}' has no member '{}'.\n  Members of '{}': {}",
                                        shownReceiver, bareMemberName, shownReceiver, bound));
                return nullptr;
            }
            // A lone arity-fitting candidate refused by the pointee rule names the conversion and cast;
            // other-arity overloads and other structs' same-named methods do not count.
            std::string arityReceiver;
            if (!arguments.empty())
            {
                arityReceiver = arguments.front().TypeAndValue.TypeName;
                if (arityReceiver.empty() && arguments.front().BaseType)
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(arguments.front().BaseType))
                        arityReceiver = st->getName().str();
            }
            auto ownMember = [&](const FunctionSymbol& c) {
                return c.IsMethod && !c.Parameters.empty()
                    && c.Parameters.front().VariableName.ends_with("__")
                    && c.Parameters.front().TypeName == arityReceiver;
            };
            const bool countOwnMembersOnly = !arityReceiver.empty()
                && std::any_of(candidates.begin(), candidates.end(), ownMember);
            const FunctionSymbol* loneByArity = nullptr;
            size_t arityMatches = 0;
            for (const auto& c : candidates)
            {
                if (countOwnMembersOnly && !ownMember(c)) continue;
                const bool fits = c.Variadic ? arguments.size() >= c.Parameters.size()
                                             : c.Parameters.size() == arguments.size();
                if (fits) { loneByArity = &c; ++arityMatches; }
            }
            if (arityMatches == 1)
            {
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    if (loneByArity->IsCxx && i < loneByArity->Parameters.size()
                        && IsStringLiteralIntoStructPointer(
                            loneByArity->Parameters[i], arguments[i].Primary))
                    {
                        LogError(DescribeStringLiteralIntoStructPointer(
                            loneByArity->Parameters[i],
                            std::format("parameter '{}' of '{}'",
                                        loneByArity->Parameters[i].VariableName,
                                        shownFunctionName)));
                        return nullptr;
                    }
                    if (TypeAndValue shown; !loneByArity->IsCxx && i < loneByArity->Parameters.size()
                        && IsNonCharPointerValueIntoString(arguments[i], loneByArity->Parameters[i], &shown))
                    {
                        LogError(std::format("no overload of '{}' matches the given arguments.\n  {}",
                                             shownFunctionName, NonCharPointerIntoStringText(shown)));
                        return nullptr;
                    }
                    TypeAndValue from;
                    TypeAndValue to;
                    if (UnrelatedPointeePair(arguments[i], *loneByArity, i, from, to)
                        && !from.IsSimd && !to.IsSimd)
                    {
                        // The overload failure keeps its name; the cast hint rides on it.
                        LogError(std::format("no overload of '{}' matches the given arguments.\n  {}",
                                             shownFunctionName,
                                             ImplicitIntegerPointeeConversionText(from, to)));
                        return nullptr;
                    }
                }
            }
            if (!receiverHasCflatArrowMember)
                for (const auto& c : candidates)
                {
                    if (c.IsCxx || c.Parameters.size() != arguments.size()) continue;
                    if (!arguments.empty() && IsCxxRecord(arguments.front().TypeAndValue.TypeName)
                        && !c.Parameters.empty()
                        && c.Parameters.front().TypeName != arguments.front().TypeAndValue.TypeName)
                        continue;
                    if (!std::all_of(arguments.begin(), arguments.end(), [](const auto& arg) {
                            return arg.TypeAndValue.VariableName.empty();
                        }))
                        continue;
                    for (size_t i = 0; i < arguments.size(); ++i)
                        if (IsImplicitPrimitiveToPointer(c.Parameters[i], arguments[i], arguments[i].Primary))
                        {
                            LogError(DescribeImplicitPrimitiveToPointer(
                                c.Parameters[i], arguments[i], arguments[i].Primary, "pass",
                                std::format("parameter '{}' of '{}'", c.Parameters[i].VariableName,
                                            shownFunctionName)));
                            return nullptr;
                        }
                }

            // A copy-deleted lvalue whose const T& overload clang refused to instantiate: the
            // call needed the copy. Offer 'move x' only when an rvalue overload is bound.
            if (!cxxMemberReceiver.empty() && !arguments.empty()
                && arguments.front().TypeAndValue.TypeName == cxxMemberReceiver)
            {
                const std::vector<NamedVariable> userArgs(arguments.begin() + 1, arguments.end());
                size_t sinkIndex = 0;
                std::string sinkParam, sinkCause;
                bool refusedRvalue = false;
                if (FindRefusedCxxCopySink(cxxMemberReceiver, bareMemberName, userArgs, sinkIndex,
                                           sinkParam, sinkCause, refusedRvalue))
                {
                    // Suggest 'move x' only when a bound T&& or by-value overload takes it.
                    const std::string& sinkType = userArgs[sinkIndex].TypeAndValue.TypeName;
                    bool moveRemedy = std::any_of(candidates.begin(), candidates.end(),
                        [&](const auto& c) {
                            if (!c.IsCxx || c.Parameters.size() != arguments.size()) return false;
                            const auto& p = c.Parameters[sinkIndex + 1];
                            return p.IsRvalueRef
                                || (!p.IsAlias && !p.CxxConstRef() && !p.Pointer
                                    && p.TypeName == sinkType);
                        });
                    if (!moveRemedy)
                    {
                        std::string spelling;
                        if (CxxSpellingForCflatType(sinkType, spelling))
                            if (auto record = cxxRecordEntries_.find(cxxMemberReceiver);
                                record != cxxRecordEntries_.end())
                                moveRemedy = std::any_of(record->second.members.begin(),
                                    record->second.members.end(), [&](const auto& member) {
                                        return member.name == bareMemberName && member.bindRefusal.empty()
                                            && !member.linkageName.empty()
                                            && member.paramTypes.size() == arguments.size()
                                            && member.paramTypes[sinkIndex + 1] == spelling;
                                    });
                    }
                    std::string message = CxxDeletedCopyMessage(userArgs[sinkIndex], sinkParam,
                                                                shownFunctionName, moveRemedy);
                    const std::string causeLine = CxxFirstDiagnosticLine(sinkCause);
                    if (!causeLine.empty()) message += std::format(" (clang: {})", causeLine);
                    LogError(message);
                    return nullptr;
                }
            }

            // A C++ candidate C++ accepts through an AMBIGUOUS conversion operator: spell that
            // ambiguity instead of a bare mismatch (clang refuses the call for the same reason).
            if (!resolvedCandidate.empty()
                && std::all_of(resolvedCandidate.begin(), resolvedCandidate.end(), [](const auto& c) {
                       return c.second.IsCxx && !c.second.Variadic; }))
                for (const auto& [ambiguousArgs, ambiguousSym] : resolvedCandidate)
                {
                    const auto ranks = RankCxxConversionSequences(ambiguousArgs, ambiguousSym);
                    if (!std::all_of(ranks.begin(), ranks.end(),
                                     [](const CxxConversionRank& r) { return r.cxxViable; }))
                        continue;
                    for (size_t i = 0; i < ranks.size(); ++i)
                        if (ranks[i].rank == 3 && ranks[i].userFunction.empty()
                            && ranks[i].ambiguousOperators.size() >= 2)
                        {
                            TypeAndValue dest;
                            dest.TypeName = ambiguousSym.Parameters[i].TypeName;
                            ReportAmbiguousCxxConversion(ambiguousArgs[i].TypeAndValue.TypeName, dest,
                                                         ranks[i].ambiguousOperators);
                            return nullptr;
                        }
                }

            // The best candidate's body failed and no sibling matches: relay clang's text.
            if (!cxxDemandRefusalRelay_.second.empty()
                && cxxDemandRefusalRelay_.first == functionNameIn)
            {
                LogError(cxxDemandRefusalRelay_.second);
                return nullptr;
            }
            if (candidates.size() == 1 && resolvedCandidate.size() == 1
                && !resolvedCandidate.front().second.IsCxx)
            {
                const auto& [resolvedArgs, resolvedSym] = resolvedCandidate.front();
                for (size_t i = 0; i < resolvedArgs.size()
                     && i < resolvedSym.Parameters.size(); ++i)
                {
                    const auto& arg = resolvedArgs[i];
                    const auto& from = arg.HasOriginalArgumentType
                        ? arg.OriginalArgumentType : arg.TypeAndValue;
                    if (IsImplicitIntegerPointeePointerConversion(
                            from, resolvedSym.Parameters[i], /*includeDepthMismatch*/ false))
                        RejectImplicitIntegerPointeePointerConversion(
                            from, resolvedSym.Parameters[i]);
                }
            }
            bool everyCandidateHasFnPtrMismatch = !candidates.empty();
            std::string fnPtrMismatchName;
            std::string fnPtrMismatchType;
            for (const auto& c : candidates)
            {
                std::vector<std::string> names;
                names.reserve(arguments.size());
                for (const auto& arg : arguments)
                    names.push_back(arg.TypeAndValue.VariableName);
                auto binding = ComputeArgumentPositions(names, c.Parameters, c.Variadic);
                if (!binding.Ok)
                {
                    everyCandidateHasFnPtrMismatch = false;
                    break;
                }
                bool candidateHasFnPtrMismatch = false;
                for (size_t argIndex = 0; argIndex < arguments.size(); ++argIndex)
                {
                    if (argIndex >= binding.PosMap.size() || binding.PosMap[argIndex] < 0) continue;
                    size_t paramIndex = (size_t)binding.PosMap[argIndex];
                    if (paramIndex >= c.Parameters.size()) continue;
                    const auto& arg = arguments[argIndex];
                    const auto& param = c.Parameters[paramIndex];
                    auto namedFunction = IsNamedFunctionValue(arg)
                        ? functionTable.find(ResolveQualifiedName(arg.CallerName))
                        : functionTable.end();
                    bool overloadedNamedFunction = namedFunction != functionTable.end()
                        && namedFunction->second.size() > 1;
                    if (param.IsFunctionPointer && overloadedNamedFunction
                        && NamedFunctionArgMismatches(arg, param))
                    {
                        candidateHasFnPtrMismatch = true;
                        fnPtrMismatchName = arg.CallerName;
                        fnPtrMismatchType = FuncPtrSpellingOf(param);
                        break;
                    }
                }
                if (!candidateHasFnPtrMismatch)
                {
                    everyCandidateHasFnPtrMismatch = false;
                    break;
                }
            }
            if (everyCandidateHasFnPtrMismatch)
                LogErrorMessage("no overload of '{}' matches function type '{}'",
                    { fnPtrMismatchName, fnPtrMismatchType });

            const size_t contextOffset = argumentContexts != nullptr
                && arguments.size() >= argumentContexts->size()
                ? arguments.size() - argumentContexts->size() : arguments.size();
            for (const auto& candidate : candidates)
            {
                if (candidate.IsCxx) continue;
                std::vector<std::string> names;
                names.reserve(arguments.size());
                for (const auto& arg : arguments)
                    names.push_back(arg.TypeAndValue.VariableName);
                const auto binding = ComputeArgumentPositions(names, candidate.Parameters,
                                                               candidate.Variadic);
                if (!binding.Ok) continue;
                size_t zeroArgIndex = arguments.size();
                for (size_t argIndex = contextOffset; argIndex < arguments.size(); ++argIndex)
                {
                    if (argIndex >= binding.PosMap.size() || binding.PosMap[argIndex] < 0)
                        continue;
                    const size_t paramIndex = static_cast<size_t>(binding.PosMap[argIndex]);
                    if (paramIndex < candidate.Parameters.size()
                        && IsFunctionValueType(candidate.Parameters[paramIndex])
                        && IsLiteralZeroSource(arguments[argIndex]))
                    {
                        zeroArgIndex = argIndex;
                        break;
                    }
                }
                if (zeroArgIndex == arguments.size()) continue;
                // Null-spelling message only when the zero is this candidate's sole mismatch.
                const auto matched = MatchFunction(arguments, candidate.Parameters,
                                                   candidate.Variadic, /*probe*/ true);
                if (matched.empty() || !LiteralZeroSlotIsSoleMismatch(matched, candidate)) continue;
                // Another overload that takes the same 0 at a non-function parameter keeps the master message.
                bool otherAcceptsZero = false;
                for (const auto& other : candidates)
                {
                    if (&other == &candidate || other.IsCxx || otherAcceptsZero) continue;
                    const auto otherMatched = MatchFunction(arguments, other.Parameters,
                                                            other.Variadic, /*probe*/ true);
                    for (size_t p = 0; p < otherMatched.size() && p < other.Parameters.size(); ++p)
                        if (!IsFunctionValueType(other.Parameters[p])
                            && IsLiteralZeroSource(otherMatched[p])
                            && LiteralZeroAcceptedAt(otherMatched[p], other.Parameters[p]))
                        {
                            otherAcceptsZero = true;
                            break;
                        }
                }
                if (otherAcceptsZero) continue;
                antlr4::ParserRuleContext* context = nullptr;
                const size_t contextIndex = zeroArgIndex - contextOffset;
                if (argumentContexts != nullptr && contextIndex < argumentContexts->size())
                    context = (*argumentContexts)[contextIndex];
                NamedVariable originalArg = arguments[zeroArgIndex];
                if (originalArg.HasOriginalArgumentType)
                    originalArg.TypeAndValue = originalArg.OriginalArgumentType;
                RejectLiteralZeroFunctionSlot(originalArg.Primary, originalArg, context);
                return nullptr;
            }

            // A C++ member of a private/protected base reached through the receiver: name the base.
            if (!receiverType.empty() && IsCxxRecord(receiverType)
                && ReportCxxMemberThroughNonPublicBase(receiverType, bareMemberName))
                return nullptr;
            const bool implicitReceiverMatchesCandidate = implicitReceiver != nullptr
                && std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
                    if (!candidate.IsMethod || candidate.Parameters.empty()) return false;
                    const std::string& ownerType = candidate.Parameters.front().TypeName;
                    const std::string& receiverType = implicitReceiver->TypeAndValue.TypeName;
                    return ownerType == receiverType
                        || (candidate.IsCxx && !receiverType.empty()
                            && IsCxxBaseOf(ownerType, receiverType));
                });
            const bool objectlessInstanceCall = !implicitReceiverMatchesCandidate
                && !lexicalAggregateScopes.empty()
                && !candidates.empty()
                && std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
                    return candidate.IsMethod && !candidate.Parameters.empty()
                        && candidate.Parameters.size() == arguments.size() + 1
                        && std::any_of(lexicalAggregateScopes.begin(), lexicalAggregateScopes.end(),
                            [&](const std::string& scope) {
                                return candidate.Parameters.front().TypeName == scope;
                            });
                });
            if (objectlessInstanceCall)
                LogError(std::format(
                    "call to non-static member function '{}' without an object argument",
                    bareMemberName));
            if (constNativeReceiver && hasConstNativeOverload
                && nativeReceiverConstSource != nullptr)
            {
                for (const auto& rejected : constReceiverNonConstCandidates)
                {
                    if (MatchFunction(arguments, rejected.Parameters).size() != arguments.size())
                        continue;
                    std::string object, reason;
                    if (!ConstReceiverReason(*nativeReceiverConstSource, object, reason)) continue;
                    std::string parameters;
                    for (size_t i = 1; i < rejected.Parameters.size(); ++i)
                        parameters += (parameters.empty() ? "" : ", ")
                            + SpellType(*this, rejected.Parameters[i]);
                    const std::string overload = bareMemberName + "(" + parameters + ")";
                    LogError(std::format(
                        "cannot call non-const member '{}' on '{}': {}, so it is read-only and "
                        "only a const member function may be called on it. The matching overload "
                        "'{}' is not declared const.",
                        bareMemberName, object, reason, overload));
                }
            }
            /*
             * CXXCALL6: a C++ class reaches a by-value enum parameter only through a conversion to that
             * enum ([conv.integral] 1: no implicit arithmetic -> enum). Name the arithmetic conversion
             * clang also refuses ("no viable conversion"); an enum result keeps the generic list.
             */
            if (candidates.size() == 1 && candidates.front().IsCxx
                && candidates.front().Parameters.size() == arguments.size())
            {
                const FunctionSymbol& only = candidates.front();
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    const TypeAndValue& param = only.Parameters[i];
                    const TypeAndValue& at = arguments[i].TypeAndValue;
                    if (param.Pointer || param.IsAlias || param.IsRvalueRef || param.ElemPointer
                        || enumBackingTypes.count(param.TypeName) == 0 || at.Pointer || at.ElemPointer
                        || !IsCxxRecord(at.TypeName)
                        || !CxxConversionOperatorTo(at.TypeName, param, false, nullptr, nullptr, nullptr,
                                                    &at).empty())
                        continue;
                    auto record = cxxRecordEntries_.find(at.TypeName);
                    if (record == cxxRecordEntries_.end()) continue;
                    std::string conversion;
                    std::string result;
                    for (const auto& member : record->second.members)
                    {
                        TypeAndValue ret;
                        if (!member.isConversion || member.isExplicit || member.isDeleted
                            || !MapCTypeToTypeAndValue(member.retType, ret, true)
                            || ret.ElemPointer || ret.IsCxxRefToPointer
                            || (ret.Pointer && member.retType.find('&') == std::string::npos)
                            || !TypeAndValue{ .TypeName = ret.TypeName }.IsPrimitive()
                            || enumBackingTypes.count(ret.TypeName) != 0
                            || !ResolveEnumTypeName(ret.TypeName).empty())
                            continue;
                        conversion = member.name;
                        result = member.retType;
                        break;
                    }
                    if (conversion.empty()) continue;
                    const size_t shownIndex = only.IsMethod ? i : i + 1;
                    LogErrorMessage("argument {} of '{}': C++ class '{}' converts through '{}' to '{}', and no "
                                    "implicit conversion reaches the enum parameter '{}' of type '{}' (clang: no "
                                    "viable conversion); cast the converted value to '{}' explicitly.",
                                    { std::to_string(shownIndex), shownFunctionName,
                                      DisplayCxxClassName(at.TypeName), conversion, result,
                                      param.VariableName, SpellType(*this, param), SpellType(*this, param) });
                    return nullptr;
                }
            }
            std::string msg = std::format("no overload of '{}' matches the given arguments.\n", shownFunctionName);

            // Recover a named-argument diagnostic only from candidates whose parameter names
            // actually bind. A losing candidate with different names must not blame the call for
            // a name miss when another candidate owns those names and failed for its types.
            std::vector<std::string> argumentNames;
            argumentNames.reserve(arguments.size());
            for (const auto& arg : arguments)
                argumentNames.push_back(arg.TypeAndValue.VariableName);
            bool replayedNameMatch = false;
            for (const auto& c : candidates)
            {
                auto binding = ComputeArgumentPositions(argumentNames, c.Parameters, c.Variadic);
                if (!binding.Ok) continue;
                replayedNameMatch = true;
                if (c.Variadic)
                    MatchFunction(arguments, c.Parameters, true, false);
                else if (!(arguments.size() == 0 && c.Parameters.size() == 0))
                    MatchFunction(arguments, c.Parameters, false, false);
            }
            // If every candidate missed the names, preserve the specific unknown/duplicate-name
            // diagnostic by replaying the first candidate once.
            if (!replayedNameMatch && !candidates.empty())
            {
                const auto& c = candidates.front();
                if (c.Variadic)
                    MatchFunction(arguments, c.Parameters, true, false);
                else if (!(arguments.size() == 0 && c.Parameters.size() == 0))
                    MatchFunction(arguments, c.Parameters, false, false);
            }

            // Call arguments
            msg += std::format("  Call arguments ({}):\n", arguments.size());
            auto displayDiagnosticType = [&](const std::string& typeName) {
                if (typeName.empty()) return typeName;
                return SpellType(*this, TypeAndValue{ .TypeName = typeName });
            };
            auto displayParameterType = [&](const TypeAndValue& parameter) {
                std::string result = SpellType(*this, parameter);
                if (result.empty())
                    result = displayDiagnosticType(parameter.TypeName) + PointerStars(parameter);
                return result;
            };
            for (size_t i = 0; i < arguments.size(); i++)
            {
                const auto& arg = arguments[i];
                std::string typeName = arg.TypeAndValue.TypeName;
                // A signed/unscoped enum keeps its identity only in InferSourceTypeName.
                if (typeName.empty() && !ResolveEnumTypeName(arg.InferSourceTypeName).empty())
                    typeName = arg.InferSourceTypeName;
                // A string literal argument carries no CFlat type name. Spell the 'char*' it
                // actually is instead of the lowered 'ptr' its machine type prints as.
                auto* argConstant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                if (typeName.empty()
                    && (arg.IsStringLiteral
                        || (argConstant != nullptr && IsStringLiteralConstant(argConstant))))
                {
                    msg += std::format("    [{}] char* {}\n", i,
                        arg.TypeAndValue.VariableName.empty()
                            ? std::string("<unnamed>") : arg.TypeAndValue.VariableName);
                    continue;
                }
                // A primitive pointer keeps its pointee in InferSourceTypeName; the opaque
                // machine type would print as 'ptr'.
                if (typeName.empty() && arg.TypeAndValue.Pointer)
                    typeName = arg.InferSourceTypeName;
                if (typeName.empty() && arg.BaseType)
                {
                    std::string typeStr;
                    llvm::raw_string_ostream rso(typeStr);
                    arg.BaseType->print(rso);
                    typeName = typeStr;
                }
                typeName = displayDiagnosticType(typeName);
                std::string name;
                if (arg.TypeAndValue.VariableName.empty())
                {
                    bool isThis = arg.IsThisReceiver || (i == 0 && !candidates.empty() &&
                                  !candidates[0].Parameters.empty() &&
                                  (candidates[0].Parameters[0].VariableName.ends_with("__")
                                   || (candidates[0].IsCxx && candidates[0].IsMethod
                                       && candidates[0].Parameters[0].VariableName == "this")));
                    name = isThis ? "<this>" : "<unnamed>";
                }
                else
                {
                    name = arg.TypeAndValue.VariableName;
                }
                msg += std::format("    [{}] {}{} {}\n", i, typeName, PointerStars(arg.TypeAndValue), name);
            }

            /*
             * A member call's candidate list is keyed by NAME alone, so an unrelated type's
             * member of the same name rides along (a std.vector<int> receiver listing CFlat
             * core `list<string>::insert`). Keep only the receiver's own members - never to
             * the point of an empty list, so a genuine free/other-type candidate still shows.
             */
            std::vector<const FunctionSymbol*> shownCandidates;
            shownCandidates.reserve(shownCandidates.size() + candidates.size());
            for (const auto& c : candidates) shownCandidates.push_back(&c);
            if (!arguments.empty() && !candidates.empty()
                && !candidates.front().Parameters.empty()
                && (candidates.front().Parameters.front().VariableName.ends_with("__")
                    || (candidates.front().IsCxx && candidates.front().IsMethod
                        && candidates.front().Parameters.front().VariableName == "this")))
            {
                std::string receiverName = arguments.front().TypeAndValue.TypeName;
                if (receiverName.empty() && arguments.front().BaseType)
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(arguments.front().BaseType))
                        receiverName = st->getName().str();
                if (!receiverName.empty())
                {
                    std::vector<const FunctionSymbol*> ownMembers;
                    for (const FunctionSymbol* c : shownCandidates)
                        if (!c->Parameters.empty()
                            && c->Parameters.front().TypeName == receiverName)
                            ownMembers.push_back(c);
                    if (!ownMembers.empty()) shownCandidates = std::move(ownMembers);
                }
            }
            if (!arguments.empty())
            {
                const int receiverCv = CxxReceiverCv(arguments.front());
                std::vector<const FunctionSymbol*> receiverCompatible;
                for (const FunctionSymbol* c : shownCandidates)
                {
                    if (!c->IsCxx || !c->IsMethod || c->Parameters.empty()) continue;
                    const bool hasDeclarationCv = c->IsCInteropDeclaration || c->IsDeleted
                        || c->CxxConst || c->CxxVolatile;
                    if (!hasDeclarationCv) continue;
                    const int memberCv = (c->CxxConst ? 1 : 0) | (c->CxxVolatile ? 2 : 0);
                    if ((receiverCv & ~memberCv) == 0) receiverCompatible.push_back(c);
                }
                if (!receiverCompatible.empty()) shownCandidates = std::move(receiverCompatible);
            }

            // Candidates
            // Only refused free operators remain: list each with the const/rvalue reason.
            const auto& refusedOperators = refusedCxxOperatorCandidates.empty()
                ? cxxFilteredOperatorCandidates_ : refusedCxxOperatorCandidates;
            if (shownCandidates.empty() && !refusedOperators.empty())
            {
                msg += std::format("  Candidates ({}):\n", refusedOperators.size());
                for (const FunctionSymbol& c : refusedOperators)
                {
                    std::string paramList;
                    // The raw C++ spelling keeps the reference (`M&`) the mapped type loses.
                    const auto rawSig = cxxFunctionSignatures_.find(c.SourceName);
                    for (size_t i = 0; i < c.Parameters.size(); i++)
                    {
                        std::string spelled = displayParameterType(c.Parameters[i]);
                        if (rawSig != cxxFunctionSignatures_.end())
                            for (const auto& raw : rawSig->second)
                                if (raw.linkageName == c.UniqueName && i < raw.paramSpellings.size())
                                    spelled = raw.paramSpellings[i];
                        paramList += (i > 0 ? ", " : "") + spelled;
                    }
                    msg += std::format("    {}({}) was rejected because the operand is const or an rvalue and the parameter is a non-const lvalue reference\n",
                        c.SourceName.starts_with(globalOperatorAlias) ? shownFunctionName
                            : StripCxxConstTwin(c.SourceName.empty() ? shownFunctionName : c.SourceName), paramList);
                }
                shownCandidates.clear();
            }
            else
                msg += std::format("  Candidates ({}):\n", shownCandidates.size());
            for (const FunctionSymbol* candidatePtr : shownCandidates)
            {
                const auto& c = *candidatePtr;
                std::string paramList;
                for (size_t i = 0; i < c.Parameters.size(); i++)
                {
                    if (i > 0) paramList += ", ";
                    const auto& p = c.Parameters[i];
                    std::string parameterType = displayParameterType(p);
                    if (p.IsMove) paramList += "move ";
                    paramList += parameterType;
                }
                const std::string candidateName = displayName.empty()
                    ? StripCxxConstTwin(c.SourceName.empty() ? shownFunctionName : c.SourceName)
                    : displayName;
                msg += std::format("    {}({})\n", candidateName, paramList);
            }

            // If exactly one resolved candidate passed MatchFunction, show per-argument type comparison
            if (resolvedCandidate.size() == 1)
            {
                const auto& [resolvedArgs, resolvedSym] = resolvedCandidate.front();
                // A C++ candidate's UniqueName is its mangled linkage name (_ZN4cppi8pick_refERi),
                // which names nothing the user wrote. The registered lookup name is the dotted
                // spelling (cppi.pick_ref), so prefer it whenever it exists.
                std::string resolvedShown = StripCxxConstTwin(!resolvedSym.SourceName.empty()
                    ? resolvedSym.SourceName
                    : SpellFunctionSymbol(*this, resolvedSym.UniqueName));
                msg += std::format("  Argument mismatch detail (single resolved candidate: {}):\n",
                    displayName.empty() ? resolvedShown : shownFunctionName);
                size_t count = std::max(resolvedArgs.size(), resolvedSym.Parameters.size());
                for (size_t i = 0; i < count; i++)
                {
                    std::string argDesc = i < resolvedArgs.size() ? resolvedArgs[i].TypeAndValue.TypeName : "<missing>";
                    if (argDesc.empty() && i < resolvedArgs.size()
                        && (resolvedArgs[i].TypeAndValue.Pointer
                            || !ResolveEnumTypeName(resolvedArgs[i].InferSourceTypeName).empty()))
                        argDesc = resolvedArgs[i].InferSourceTypeName;
                    if (argDesc.empty() && i < resolvedArgs.size() && resolvedArgs[i].BaseType)
                    {
                        std::string typeStr;
                        llvm::raw_string_ostream rso(typeStr);
                        resolvedArgs[i].BaseType->print(rso);
                        argDesc = typeStr;
                    }
                    argDesc = displayDiagnosticType(argDesc);
                    std::string argPtr = i < resolvedArgs.size() ? PointerStars(resolvedArgs[i].TypeAndValue) : "";
                    std::string paramDesc = i < resolvedSym.Parameters.size()
                        ? displayDiagnosticType(resolvedSym.Parameters[i].TypeName) : "<missing>";
                    std::string paramPtr = i < resolvedSym.Parameters.size() ? PointerStars(resolvedSym.Parameters[i]) : "";
                    if (i < resolvedArgs.size()
                        && resolvedArgs[i].IsCxxAddressOfPointerValue)
                        argPtr += " (address-of pointer value)";
                    if (i < resolvedSym.Parameters.size()
                        && resolvedSym.Parameters[i].IsCxxRefToPointer)
                        paramPtr += " (reference to pointer)";
                    msg += std::format("    [{}] arg={}{}  param={}{}\n", i, argDesc, argPtr, paramDesc, paramPtr);
                }
            }

            /*
             * Name the mechanism when a C++ candidate was dropped because the one implicit
             * user-defined conversion its parameter needs runs through an `explicit`
             * constructor. The dump above prints only `arg=int param=cppexc.Ex`.
             */
            for (const auto& c : candidates)
            {
                auto pi = c.Parameters.begin();
                bool named = false;
                for (size_t i = 0; i < arguments.size() && pi != c.Parameters.end(); i++, ++pi)
                {
                    // The implicit object argument of a member call never takes a user-defined
                    // conversion, exactly as in the ranking loop.
                    if (c.IsCxx && c.IsMethod && i == 0) continue;
                    const bool byValueParam = c.IsCxx && i < c.Recipe.paramSlots.size()
                        && c.Recipe.paramSlots[i].kind == AbiSlot::ByVal;
                    const bool indirectValueParam = c.IsCxx && c.CxxAbi.valid
                        && i < c.CxxAbi.params.size()
                        && c.CxxAbi.params[i].kind
                            == cflat_cinterop::RawAbiSlot::Indirect;
                    std::string note = DescribeCxxImplicitArgumentBlock(
                        arguments[i], *pi, byValueParam || indirectValueParam);
                    // A by-value base reached through two subobjects: name clang's reason.
                    if (note.empty() && !pi->Pointer && !pi->IsAlias
                        && !arguments[i].TypeAndValue.Pointer
                        && IsCxxAmbiguousBase(arguments[i].TypeAndValue.TypeName, pi->TypeName))
                        note = std::format(
                            "ambiguous conversion from derived class '{}' to base class '{}'",
                            DisplayCxxClassName(arguments[i].TypeAndValue.TypeName),
                            DisplayCxxClassName(pi->TypeName));
                    if (note.empty()) continue;
                    msg += std::format("  [{}] argument {}: {}\n",
                        StripCxxConstTwin(c.SourceName.empty() ? shownFunctionName : c.SourceName),
                        i, note);
                    named = true;
                    break;
                }
                if (named) break;
            }

            // A C++ implicit-conversion wrapper this call attempted and clang or registration refused.
            if (!implicitConversionRefusal.empty())
                msg += std::format("  implicit argument conversion refused: {}\n",
                                   implicitConversionRefusal);

            // Name the mechanism when a candidate was dropped for a function-pointer SIGNATURE:
            // the dump above prints only `arg=ptr param=__c_fn_ptr`, which points at no cause.
            for (const auto& c : candidates)
            {
                auto pi = c.Parameters.begin();
                for (size_t i = 0; i < arguments.size() && pi != c.Parameters.end(); i++, ++pi)
                {
                    if (!pi->IsFunctionPointer && !IsEncodedClosureType(pi->TypeName)) continue;
                    const TypeAndValue& functionPointerArgument = arguments[i].HasOriginalArgumentType
                        ? arguments[i].OriginalArgumentType : arguments[i].TypeAndValue;
                    std::string why = DescribeFuncPtrSignatureMismatch(functionPointerArgument, *pi);
                    if (why.empty() && c.IsCxx
                        && NamedFunctionArgMismatches(arguments[i], *pi))
                    {
                        auto* function = llvm::dyn_cast_or_null<llvm::Function>(arguments[i].Primary);
                        const TypeAndValue actual = FuncPtrSigOfBoundFunction(
                            arguments[i].CallerName, function);
                        if (actual.IsFunctionPointer)
                            why = std::format("function-pointer signature mismatch: parameter takes '{}' "
                                "but function '{}' has '{}'", FuncPtrSpellingOf(*pi),
                                arguments[i].CallerName, FuncPtrSpellingOf(actual));
                    }
                    if (why.empty()) continue;
                    msg += std::format("  [{}] {}\n",
                        StripCxxConstTwin(c.SourceName.empty()
                            ? SpellFunctionSymbol(*this, c.UniqueName) : c.SourceName),
                        why);
                    break;
                }
            }

            /*
             * Same service for the parameters a refuted funcptr candidate used to rebind onto:
             * opaque pointers make the dump above print two indistinguishable `ptr`s. Conditioned to
             * fire ONLY where the code-value gate is what refused, and the gate's question differs
             * per arm, so this condition is per-arm too. The NON-VARIADIC sites judge only an
             * argument in their own empty-TypeName shape (without that it misdirects: an arity
             * mismatch or a `__closure_fat_ptr` argument, which the non-empty-TypeName branch
             * rejects and where no such gate exists, would claim the line) and only a data
             * parameter. The VARIADIC gate calls ArgumentIsCodeValue unconditionally against every
             * declared parameter, so both requirements are dropped for a variadic candidate - a fat
             * `Lambda<T>` value into `lam(Rec*, ...)` is refused there and otherwise got no line.
             */
            for (const auto& c : candidates)
            {
                bool arityFits = c.Variadic ? arguments.size() >= c.Parameters.size()
                                            : arguments.size() == c.Parameters.size();
                if (!arityFits) continue;
                auto pi = c.Parameters.begin();
                for (size_t i = 0; i < arguments.size() && pi != c.Parameters.end(); i++, ++pi)
                {
                    if (!c.Variadic && !arguments[i].TypeAndValue.TypeName.empty()) continue;
                    if (!ArgumentIsCodeValue(arguments[i], arguments[i].CastOccurrenceId)) continue;
                    bool refused = c.Variadic ? !ParameterAcceptsCodeValue(*pi) : ParameterStoresData(*pi);
                    if (!refused) continue;
                    // Per-shape wording: "data type" is false at the scalar cell the variadic arm
                    // also judges, and a rejection's message must be true where it fires.
                    if (ParameterStoresData(*pi))
                    {
                        const bool voidPointer = pi->Pointer && pi->ValuePointerDepth() == 1
                            && !pi->ElemPointer && ResolveTypeAlias(pi->TypeName) == "void";
                        const bool conditionalJoin = arguments[i].Primary != nullptr
                            && FindNullCoalesceJoin(arguments[i].Primary) != nullptr
                            && JoinCarriesCodeValue(arguments[i].Primary,
                                arguments[i].CastOccurrenceId);
                        if (voidPointer && conditionalJoin)
                        {
                            const std::string spelling = displayParameterType(*pi);
                            msg += std::format("  [{}] {}\n", SpellFunctionSymbol(*this, c.UniqueName),
                                DescribeCodeValueIntoData(spelling, "initialize", spelling));
                        }
                        else
                            msg += std::format("  [{}] parameter {} is a data type ('{}') and the argument is "
                                "a function-pointer or closure VALUE - code does not convert to a data "
                                "pointer.\n", SpellFunctionSymbol(*this, c.UniqueName), i,
                                displayParameterType(*pi));
                    }
                    else
                        msg += std::format("  [{}] parameter {} has type '{}' and the argument is a "
                            "function-pointer or closure VALUE - code does not convert to a "
                            "non-pointer type.\n", SpellFunctionSymbol(*this, c.UniqueName), i,
                            displayParameterType(*pi));
                    break;
                }
            }

            /*
             * Name the mechanism when a candidate was dropped for pointer DEPTH. Fires only where
             * the depth gate is what refused - both sides proven, which is the same condition
             * TypeAndValue::IsTypeMatch tests - so the wording is true wherever it appears.
             */
            for (const auto& c : candidates)
            {
                bool arityFits = c.Variadic ? arguments.size() >= c.Parameters.size()
                                            : arguments.size() == c.Parameters.size();
                if (!arityFits) continue;
                auto pi = c.Parameters.begin();
                for (size_t i = 0; i < arguments.size() && pi != c.Parameters.end(); i++, ++pi)
                {
                    const int argumentDepth = arguments[i].TypeAndValue.EffectiveProvenPointerDepth();
                    const int parameterDepth = pi->ProvenPointerDepth();
                    if (!arguments[i].ArgumentPointerDepthRefuses(*pi)) continue;
                    const bool tooDeep = argumentDepth > parameterDepth;
                    const bool legacyTooDeep = tooDeep && argumentDepth == 2 && parameterDepth == 1;
                    const bool legacyTooShallow = !tooDeep && argumentDepth == 1 && parameterDepth == 2;
                    // A mangled instantiation name is not writable source, so the advice clause is
                    // dropped rather than naming a type the user cannot spell.
                    TypeAndValue parameterBase = *pi;
                    parameterBase.Pointer = false;
                    parameterBase.ElemPointer = false;
                    parameterBase.PointerDepth = 0;
                    parameterBase.IsArrayView = false;
                    std::string shown = SpellType(*this, parameterBase);
                    TypeAndValue shownArgument = arguments[i].TypeAndValue;
                    if (shownArgument.TypeName.empty() && !legacyTooDeep && !legacyTooShallow)
                        shownArgument.TypeName = pi->TypeName;
                    std::string argShown = SpellType(*this, shownArgument);
                    const bool writable = !shown.empty();
                    // A PRIMITIVE pointer argument carries no CFlat TypeName at all, so the depth
                    // is all that is known about it - say only that, never "type '**'".
                    auto argType = [&](const char* stars, const char* unnamed) {
                        return argShown.empty() ? std::string(unnamed)
                                                : std::format("type '{}{}'", argShown, stars);
                    };
                    if (!legacyTooDeep && !legacyTooShallow)
                    {
                        std::string parameterShown = SpellType(*this, *pi);
                        if (parameterShown.empty()) parameterShown = std::format("pointer depth {}", parameterDepth);
                        std::string argumentShown = argShown.empty()
                            ? std::format("pointer depth {}", argumentDepth) : argShown;
                        msg += std::format("  [{}] parameter {} '{}' has type '{}' and the argument has type '{}' - "
                                           "the pointer depths differ.\n",
                            SpellFunctionSymbol(*this, c.UniqueName), i, pi->VariableName,
                            parameterShown, argumentShown);
                    }
                    else if (legacyTooDeep)
                    {
                        std::string advice = writable
                            ? std::format(", or declare the parameter as '{}**'", shown) : std::string();
                        // A `T*[N]` argument decays to the element-0 ADDRESS, so the type the
                        // callee receives is `T**`; say so rather than naming the array.
                        std::string arrayElementShown = argShown;
                        if (arrayElementShown.ends_with("*"))
                            arrayElementShown.pop_back();
                        std::string how = arguments[i].TypeAndValue.IsProvenDecayedDoublePointer()
                            && !arrayElementShown.empty()
                            ? std::format(" (a '{}*[{}]' array decays to '{}**')", arrayElementShown,
                                arguments[i].TypeAndValue.ConstArraySize, arrayElementShown)
                            : std::string();
                        msg += std::format("  [{}] parameter {} '{}' has type '{}*' and the argument has "
                            "{}{} - there is no implicit dereference. Dereference it with '*' at "
                            "the call site{}.\n",
                            SpellFunctionSymbol(*this, c.UniqueName), i, pi->VariableName, shown,
                            argType("", "one more level of indirection"), how, advice);
                    }
                    else if (legacyTooShallow)
                    {
                        std::string advice = writable
                            ? std::format(", or declare the parameter as '{}*'", shown) : std::string();
                        msg += std::format("  [{}] parameter {} '{}' has type '{}**' and the argument has "
                            "{} - there is no implicit address-of. Take its address with '&' at "
                            "the call site{}.\n",
                            SpellFunctionSymbol(*this, c.UniqueName), i, pi->VariableName, shown,
                            argType("", "one fewer level of indirection"), advice);
                    }
                    break;
                }
            }

            for (const auto& c : candidates)
            {
                const bool arityFits = c.Variadic ? arguments.size() >= c.Parameters.size()
                                                  : arguments.size() == c.Parameters.size();
                if (!c.IsCxx || !arityFits) continue;
                for (size_t i = 0; i < arguments.size() && i < c.Parameters.size(); ++i)
                {
                    const auto& arg = arguments[i].TypeAndValue;
                    if (CxxEnumParameterRefusesArgument(arguments[i], arg, c.Parameters[i]))
                    {
                        TypeAndValue shownEnum = c.Parameters[i];
                        shownEnum.Pointer = shownEnum.IsAlias = shownEnum.IsRvalueRef = false;
                        msg += std::format(
                            "  argument {} is not an enum; C++ has no implicit conversion to enum "
                            "'{}' - cast it explicitly.\n",
                            i, displayParameterType(shownEnum));
                        break;
                    }
                    if ((!arg.IsScopedEnum && !IsScopedEnumTypeName(arg.TypeName))
                        || IsScopedEnumMatch(arg, c.Parameters[i])) continue;
                    msg += std::format(
                        "  argument {} is scoped C++ enum '{}' and cannot be implicitly converted to '{}'.\n",
                        i, SpellType(*this, arg), displayParameterType(c.Parameters[i]));
                    break;
                }
            }

            // A reference conversion operator inherited through a non-public base: clang's access error.
            if (resolvedCandidate.size() == 1 && resolvedCandidate.front().second.IsCxx)
            {
                const auto& [refArgs, refSym] = resolvedCandidate.front();
                for (size_t i = 0; i < refArgs.size() && i < refSym.Parameters.size(); ++i)
                    if (!(refSym.IsMethod && i == 0))
                        if (const std::string block = CxxInaccessibleReferenceConversionRefusal(
                                refArgs[i], refSym.Parameters[i]); !block.empty())
                            LogError(std::format("argument {} of '{}': {}", i, shownFunctionName, block));
            }
            if (resolvedCandidate.size() == 1)
            {
                const auto& [rvalueArgs, rvalueSym] = resolvedCandidate.front();
                for (size_t i = 0; i < rvalueArgs.size() && i < rvalueSym.Parameters.size(); ++i)
                {
                    if (!rvalueSym.Parameters[i].IsRvalueRef
                        || (rvalueSym.IsCxx ? IsCxxRvalueReferenceArgument(rvalueArgs[i])
                                            : IsRvalueReferenceArgument(rvalueArgs[i])))
                        continue;
                    if (rvalueSym.IsCxx && IsCopyDeletedCxxLvalue(rvalueArgs[i]))
                    {
                        const std::string sibling = refusedConstRefSibling(rvalueArgs, i);
                        std::string cause;
                        if (refusedCopySinkAt(rvalueArgs, i, cause))
                        {
                            std::string message = CxxDeletedCopyMessage(rvalueArgs[i],
                                rvalueSym.Parameters[i].VariableName, shownFunctionName,
                                /*moveRemedy*/ true);
                            const std::string causeLine = CxxFirstDiagnosticLine(cause);
                            if (!causeLine.empty()) message += std::format(" (clang: {})", causeLine);
                            LogError(message);
                        }
                        else if (!sibling.empty())
                            LogError(sibling);
                    }
                    std::string block = rvalueSym.IsCxx
                        ? DescribeCxxImplicitArgumentBlock(rvalueArgs[i], rvalueSym.Parameters[i], false)
                        : std::string();
                    if (block.empty() && rvalueSym.IsCxx)
                        block = CxxRvalueRefBindRefusal(rvalueArgs[i], rvalueSym.Parameters[i]);
                    if (!block.empty())
                        LogError(std::format("argument {} of '{}': {}", i, shownFunctionName, block));
                    else
                        LogErrorMessage(
                            "parameter '{}' of '{}' is an rvalue reference; pass 'move <arg>' or a temporary",
                            { rvalueSym.Parameters[i].VariableName, shownFunctionName });
                }
            }

            // A failed by-value conversion can be locally ambiguous even though the call's
            // overload set has only one candidate. Ask clang for that constructor diagnosis,
            // but only after the local constructor table independently finds an ambiguity.
            std::string byValueCtorAmbiguity;
            for (const auto& c : candidates)
            {
                if (!c.IsCxx) continue;
                for (size_t i = 0; i < arguments.size() && i < c.Parameters.size(); ++i)
                {
                    const auto& param = c.Parameters[i];
                    const auto& arg = arguments[i];
                    if (IsCxxReferenceParameter(c, i) || !IsCxxRecord(param.TypeName)
                        || arg.TypeAndValue.Pointer || IsCxxRecord(arg.TypeAndValue.TypeName)
                        || arg.TypeAndValue.IsScopedEnum)
                        continue;
                    TypeAndValue sourceType = arg.TypeAndValue;
                    if (sourceType.TypeName.empty())
                    {
                        sourceType.TypeName = arg.InferSourceTypeName;
                        if (sourceType.TypeName.empty() && arg.BaseType != nullptr
                            && arg.BaseType->isIntegerTy())
                        {
                            const unsigned bits = arg.BaseType->getIntegerBitWidth();
                            sourceType.TypeName = bits == 1 ? "bool" : bits <= 8 ? "i8"
                                : bits <= 16 ? "short" : bits <= 32 ? "int" : "i64";
                        }
                    }
                    if (sourceType.TypeName.empty() || IsCxxRecord(sourceType.TypeName)) continue;
                    sourceType.VariableName.clear();
                    NamedVariable probe = arg;
                    probe.TypeAndValue = sourceType;
                    const std::vector<NamedVariable> probeArgs{ probe };
                    std::string localWhy;
                    if (SelectCxxConstructor(param.TypeName, { sourceType }, localWhy,
                            /*allowNumericConversions*/ true, &probeArgs,
                            /*allowExplicit*/ false) != nullptr
                        || localWhy.find("more than one constructor overload") == std::string::npos)
                        continue;
                    std::string wrapperName;
                    std::string wrapperError;
                    RequestCxxVariadicConstructor(param.TypeName, { probe }, wrapperName,
                                                   wrapperError, /*copyInit*/ true);
                    const std::string cause = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
                    if (cause.find("ambiguous") != std::string::npos)
                    {
                        byValueCtorAmbiguity = cause;
                        break;
                    }
                }
                if (!byValueCtorAmbiguity.empty()) break;
            }
            if (!byValueCtorAmbiguity.empty())
            {
                const size_t lineEnd = msg.find('\n');
                msg.insert(lineEnd == std::string::npos ? msg.size() : lineEnd,
                           std::format(" (clang: {})", byValueCtorAmbiguity));
            }
            LogRawError(msg);
            return nullptr;
        }

        std::string diagnosticFunctionName = displayName.empty()
            ? SpellFunctionSymbol(*this, functionName) : displayName;
        if (displayName.empty() && diagnosticFunctionName == functionName)
            diagnosticFunctionName = SpellType(*this, TypeAndValue{ .TypeName = functionName });

        // A class default built in place: call the C++ declaration itself, as clang does.
        if (candidate.UniqueName.starts_with("__cflat_dflt_"))
            SwitchCxxDefaultWrapperToDirect(candidate, matched);

        if (matched.size() < candidate.Parameters.size())
        {
            for (size_t i = matched.size(); i < candidate.Parameters.size(); ++i)
            {
                const auto& def = i < candidate.DefaultArguments.size()
                    ? candidate.DefaultArguments[i] : cflat_cinterop::RawDefaultArg{};
                if (def.kind == "nonconst" || def.kind.empty())
                    LogErrorMessage(
                        "call to '{}' omits parameter '{}' whose default argument is not a constant expression; pass it explicitly",
                        { diagnosticFunctionName, candidate.Parameters[i].VariableName });
                NamedVariable value;
                value.TypeAndValue = candidate.Parameters[i];
                value.TypeAndValue.VariableName = candidate.Parameters[i].VariableName;
                if (def.kind == "cflat_callsite")
                {
                    if (activeCFlatDefaultArgumentEvaluations.contains(
                            { candidate.UniqueName, i }))
                        return CreateOverloadedFunctionCall(
                            functionNameIn, inputArguments, forceRoot, displayName,
                            cxxMemberReceiver, postfixMemberCall, enclosingFunctionName,
                            allowOperatorAliasReturnStringTemp, operatorReceiverStorage,
                            implicitReceiver, lexicalAggregateScopes, additionalCandidate,
                            reportNullPointerTemplateAmbiguity, argumentContexts);
                    value.IsDefaultParamForward = true;
                    auto hasInlineDefaultInitializer = [&]() {
                        auto contexts = cflatDefaultArgumentContexts.find(candidate.UniqueName);
                        if (contexts == cflatDefaultArgumentContexts.end()
                            || i >= contexts->second.size()
                            || contexts->second[i].Initializer == nullptr)
                            return false;
                        auto* initializer = contexts->second[i].Initializer;
                        return initializer->assignmentExpression() != nullptr
                            || (IsNativeCallSiteDefaultParam(candidate.Parameters[i])
                                && (initializer->Default() != nullptr
                                    || initializer->LeftBrace() != nullptr));
                    };
                    // A deferred (-3 / -2) default is filled after the C++ parameter slots are built:
                    // a by-value C++ object, or a scalar after a deferred default (left to right).
                    const auto& defaultParam = candidate.Parameters[i];
                    const bool deferrableDefault = i < candidate.Recipe.paramSlots.size()
                        && candidate.Recipe.paramSlots[i].kind == AbiSlot::ByVal
                        && IsForeignNontrivialCxxClass(defaultParam.TypeName);
                    const bool deferrableScalar = !deferrableDefault && defaultParam.IsPrimitive()
                        && !defaultParam.Pointer && !defaultParam.IsAlias
                        && !defaultParam.IsRvalueRef && !defaultParam.IsArrayView;
                    bool deferFactory = deferrableScalar
                        && std::any_of(matched.begin(), matched.end(), [](const NamedVariable& m) {
                               return m.CxxDefaultInitIndex == -3 || m.CxxDefaultInitIndex == -2;
                           });
                    for (size_t argIndex = 0; deferrableDefault && argIndex < matched.size()
                         && argIndex < candidate.Parameters.size()
                         && argIndex < candidate.Recipe.paramSlots.size(); ++argIndex)
                    {
                        const auto& argParam = candidate.Parameters[argIndex];
                        const auto& slot = candidate.Recipe.paramSlots[argIndex];
                        if (slot.kind == AbiSlot::ByVal
                            && IsForeignNontrivialCxxClass(argParam.TypeName)
                            && !IsOwnedCxxPrvalueArgument(matched[argIndex], slot.structTy))
                        {
                            deferFactory = true;
                            break;
                        }
                    }
                    if (deferFactory)
                    {
                        value.CallerName = def.value;
                        value.CxxDefaultInitIndex = hasInlineDefaultInitializer() ? -3 : -2;
                    }
                    else
                    {
                        bool evaluatedInline = false;
                        if (hasInlineDefaultInitializer() && cflatDefaultArgumentEvaluator)
                        {
                            auto parsed = cflatDefaultArgumentEvaluator(
                                candidate.UniqueName, i, candidate.Parameters[i], matched);
                            if (parsed.Primary != nullptr || parsed.Storage != nullptr)
                            {
                                parsed.IsDefaultParamForward = parsed.IsRvalue || parsed.IsCxxPrvalueTemp;
                                if (parsed.Storage == nullptr && parsed.Primary == lastCxxRetValue_
                                    && lastCxxRetTemp_ != nullptr)
                                {
                                    parsed.Storage = lastCxxRetTemp_;
                                    parsed.IsCxxPrvalueTemp = true;
                                }
                                else if (parsed.Storage == nullptr
                                    && parsed.Primary == lastLoweredRetValue_
                                    && lastLoweredRetTemp_ != nullptr)
                                {
                                    parsed.Storage = lastLoweredRetTemp_;
                                    parsed.IsCxxPrvalueTemp = true;
                                }
                                // A scalar default converts like the declaration `T p = expr;`.
                                llvm::Type* scalarType = deferrableScalar
                                    ? GetType(candidate.Parameters[i]) : nullptr;
                                if (scalarType != nullptr && parsed.Primary != nullptr
                                    && parsed.Primary->getType() != scalarType
                                    && (parsed.Primary->getType()->isIntegerTy()
                                        || parsed.Primary->getType()->isFloatingPointTy()))
                                {
                                    const bool sourceUnsigned
                                        = parsed.TypeAndValue.IsUnsignedInteger() != -1;
                                    llvm::Value* converted = scalarType->isIntegerTy(1)
                                        ? CoerceToBoolCondition(parsed.Primary)
                                        : ConvertScalarToType(parsed.Primary, scalarType, sourceUnsigned,
                                              candidate.Parameters[i].IsUnsignedInteger() != -1);
                                    NamedVariable scalar;
                                    scalar.TypeAndValue = candidate.Parameters[i];
                                    scalar.Primary = converted;
                                    scalar.BaseType = converted->getType();
                                    scalar.IsRvalue = true;
                                    scalar.IsDefaultParamForward = true;
                                    parsed = std::move(scalar);
                                }
                                // A struct default of another type is the spelled `T(expr)` (part B).
                                if (NativeConvertingCtorArgument(parsed, candidate.Parameters[i]))
                                {
                                    if (ConvertThroughNativeConvertingCtor(parsed, candidate.Parameters[i])
                                        != CxxConvertingCtorResult::Converted)
                                        return nullptr;
                                    parsed.IsDefaultParamForward = true;
                                }
                                else if (RefuseUnconvertibleNativeStructDefault(
                                             parsed, candidate.Parameters[i], i))
                                    return nullptr;
                                value = std::move(parsed);
                                evaluatedInline = true;
                            }
                        }
                        if (!evaluatedInline)
                        {
                            llvm::Value* generated = CreateOverloadedFunctionCall(def.value, {});
                            if (generated == nullptr)
                                LogErrorMessage("cannot evaluate default argument for parameter '{}' of '{}'",
                                                { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                            value.Primary = generated;
                            value.BaseType = generated->getType();
                            value.IsRvalue = true;
                            // The factory returned a value: an alias parameter binds to (and the
                            // call owns) it, as for an explicit `f(mk())`.
                            if (!value.TypeAndValue.Pointer) value.TypeAndValue.IsAlias = false;
                            if (lastCxxRetValue_ == generated && lastCxxRetTemp_ != nullptr)
                                value.Storage = lastCxxRetTemp_;
                            else if (lastLoweredRetValue_ == generated && lastLoweredRetTemp_ != nullptr)
                                value.Storage = lastLoweredRetTemp_;
                            value.IsCxxPrvalueTemp = true;
                        }
                    }
                    matched.push_back(std::move(value));
                    continue;
                }
                value.BaseType = GetType(candidate.Parameters[i]);
                if (value.BaseType == nullptr)
                    LogErrorMessage("cannot lower default argument for parameter '{}' of '{}'",
                                    { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                if (def.kind == "nullptr")
                {
                    if (!value.BaseType->isPointerTy())
                        LogErrorMessage("default nullptr for parameter '{}' of '{}' is not a pointer",
                                        { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                    value.Primary = llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(value.BaseType));
                }
                else if (value.BaseType->isIntegerTy(1) && def.kind == "bool")
                {
                    value.Primary = llvm::ConstantInt::get(value.BaseType, def.value != "0");
                }
                else if (value.BaseType->isIntegerTy())
                {
                    llvm::APInt folded(value.BaseType->getIntegerBitWidth(), def.value, 10);
                    value.Primary = llvm::ConstantInt::get(*context, folded);
                }
                else if (value.BaseType->isFloatingPointTy())
                {
                    value.Primary = llvm::ConstantFP::get(value.BaseType, std::stod(def.value));
                }
                else
                    LogErrorMessage("default argument for parameter '{}' of '{}' has an unsupported type",
                                    { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                value.IsRvalue = true;
                matched.push_back(std::move(value));
            }
        }

        // A NAMED std::nullptr_t is the null constant: lower it as the bare literal at any
        // pointer-shaped C++ parameter (function pointer, multi-level pointer) before conversion.
        if (candidate.IsCxx)
            for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
            {
                const auto& param = candidate.Parameters[i];
                auto& arg = matched[i];
                if (!IsCxxNullTypedArgument(arg)
                    || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary)
                    || param.IsCxxNullptrT || param.IsAlias || param.IsRvalueRef
                    || param.IsCxxRefToPointer || CxxSpellingIsNullptrT(CxxReferenceParameterSpelling(candidate, i))
                    || !(param.IsFunctionPointer || param.Pointer))
                    continue;
                arg.Primary = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*context));
                arg.BaseType = arg.Primary->getType();
                arg.Storage = nullptr;
                arg.TypeAndValue = {};
                arg.TypeAndValue.IsCxxNullptrT = true;
            }

        // Materialize a borrowed pointer view only after this CFlat overload has won.
        for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
        {
            const auto& param = candidate.Parameters[i];
            // A data-pointer null cast is refused at a native function slot too (ruling 2026-11-18).
            if ((candidate.IsCxx || matched[i].IsDataNullCast) && matched[i].Primary != nullptr
                && (param.IsFunctionPointer
                    || (!param.Pointer && (IsStdFunctionTypeName(param.TypeName)
                                           || IsStdFunctionSpecialization(param.TypeName)))))
                RejectLiteralZeroFunctionSlot(matched[i].Primary, matched[i]);
            auto& arg = matched[i];
            if (candidate.IsCxx || !param.IsArrayView || param.IsMove || param.IsUnique
                || param.IsOwningSink || !IsCxxContiguousViewSource(arg, param))
                continue;

            const std::string receiverType = arg.TypeAndValue.TypeName;
            bool useConstData = false;
            IsCxxContiguousViewSource(arg, param, &useConstData);
            // The const twin registers under a synthetic name only when 'data' is projected.
            if (IsCxxRecord(receiverType)) EnsureCxxMemberProjected(receiverType, "data");
            llvm::Value* count = CreateOverloadedFunctionCall(
                "size", { arg }, false, "size", receiverType, true, enclosingFunctionName);
            llvm::Value* data = CreateOverloadedFunctionCall(
                useConstData ? "__cflat_view_decay_const_data" : "data",
                { arg }, false, "data", useConstData ? "" : receiverType,
                !useConstData, enclosingFunctionName);
            if (count == nullptr || data == nullptr || !data->getType()->isPointerTy())
                LogError(std::format("cannot materialize contiguous view for parameter '{}' of '{}'",
                                     param.VariableName, diagnosticFunctionName));

            auto* countType = llvm::dyn_cast<llvm::IntegerType>(count->getType());
            if (countType == nullptr)
                LogError(std::format("size() for contiguous view parameter '{}' of '{}' must return an integer",
                                     param.VariableName, diagnosticFunctionName));
            llvm::Type* lengthType = llvm::Type::getInt64Ty(*context);
            if (countType->getBitWidth() < 64)
                count = builder->CreateZExt(count, lengthType, "view_size");
            else if (countType->getBitWidth() > 64)
                count = builder->CreateTrunc(count, lengthType, "view_size");

            arg.Primary = data;
            arg.Storage = nullptr;
            arg.BaseType = data->getType();
            arg.TypeAndValue = param;
            arg.IsOwning = false;
            arg.IsOwningStruct = false;
            arg.IsOwningString = false;
            arg.IsExplicitMove = false;
            arg.IsRvalue = true;
            arg.RawArrayLength = count;
        }

        // A scalar can bind to a C++ class reference through an implicit converting constructor.
        // Materialize those temporaries only after overload selection so the selected constructor
        // and the selected function agree on the same C++ conversion.
        for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
        {
            const auto& param = candidate.Parameters[i];
            auto& arg = matched[i];
            if (!param.Pointer || param.IsAlias || param.IsCxxRefToPointer || param.CxxConstRef()
                || param.IsRvalueRef || arg.TypeAndValue.Pointer
                || !IsCxxRecord(arg.TypeAndValue.TypeName))
                continue;
            if (auto* referent = CxxReferenceResultAsPointer(
                    param, arg, std::format("parameter '{}' of '{}'", param.VariableName,
                                            diagnosticFunctionName)))
            {
                arg.Primary = referent;
                arg.Storage = nullptr;
                arg.BaseType = referent->getType();
                arg.TypeAndValue = param;
                arg.IsRvalue = false;
            }
        }
        for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
        {
            const auto& param = candidate.Parameters[i];
            const size_t sourceTemplate = matched[i].TypeAndValue.TypeName.find('$');
            const size_t targetTemplate = param.TypeName.find('$');
            const bool bothTemplateSpecializations = sourceTemplate != std::string::npos
                && targetTemplate != std::string::npos;
            const bool cxxByValueParam = candidate.IsCxx
                && ((i < candidate.Recipe.paramSlots.size()
                     && candidate.Recipe.paramSlots[i].kind == AbiSlot::ByVal)
                    || (candidates.size() > 1 && bothTemplateSpecializations && !param.Pointer
                        && !param.IsAlias && !param.IsRvalueRef && IsCxxRecord(param.TypeName)));
            const bool cxxIndirectValueParam = candidate.IsCxx
                && candidate.CxxAbi.valid
                && i < candidate.CxxAbi.params.size()
                && candidate.CxxAbi.params[i].kind
                    == cflat_cinterop::RawAbiSlot::Indirect;
            if (candidate.IsCxx && candidate.IsMethod && i == 0) continue;  // receiver: no UDC
            const auto& arg = matched[i];
            if (!candidate.IsCxx && !arg.TypeAndValue.Pointer
                && (param.Pointer || param.IsAlias) && IsCxxRecord(param.TypeName)
                && HasImplicitClassConversionOperator(arg.TypeAndValue.TypeName,
                                                       /*includePointerTargets*/ true))
            {
                bool ambiguous = false;
                std::vector<std::string> ambiguousCandidates;
                CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param, false, nullptr,
                    &ambiguous, &ambiguousCandidates, &arg.TypeAndValue, nullptr,
                    /*allowTemplateRequest*/ false);
                if (ambiguous)
                    ReportAmbiguousCxxConversion(arg.TypeAndValue.TypeName, param,
                                                 ambiguousCandidates);
            }
            const bool referenceConversionOperator = (param.IsAlias || param.IsRvalueRef)
                && !param.IsCxxRefToPointer && !param.ElemPointer
                && IsCxxRecord(param.TypeName) && !arg.TypeAndValue.Pointer
                && !CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param, false,
                    nullptr, nullptr, nullptr, &arg.TypeAndValue).empty();
            if (referenceConversionOperator)
            {
                if (!ApplyCxxConversionOperator(matched[i], param, false))
                    LogErrorMessage("cannot bind C++ reference argument for '{}'",
                                    { diagnosticFunctionName });
                continue;
            }
            const bool pointerConversionOperator = param.Pointer
                && !param.IsAlias && !param.IsCxxRefToPointer && !param.IsFunctionPointer
                && !arg.TypeAndValue.Pointer
                && !CxxConversionOperatorTo(arg.TypeAndValue.TypeName, param, false,
                    nullptr, nullptr, nullptr, &arg.TypeAndValue).empty();
            if (pointerConversionOperator)
            {
                if (!ApplyCxxConversionOperator(matched[i], param, false))
                    LogErrorMessage("cannot materialize implicit C++ pointer conversion for '{}'",
                                    { diagnosticFunctionName });
                continue;
            }
            if (param.Pointer && !param.IsAlias && !param.IsCxxRefToPointer && !param.CxxConstRef()
                && !param.IsRvalueRef && !arg.TypeAndValue.Pointer
                && IsCxxRecord(param.TypeName) && IsCxxRecord(arg.TypeAndValue.TypeName))
                continue;
            /*
             * A CFlat callee picked through a class-pointer converting ctor while a `bool` sibling
             * exists: C++ would take pointer -> bool, which CFlat call arguments refuse, so name it
             * instead of silently calling the other overload.
             */
            if (!candidate.IsCxx && arg.AllowCxxClassPointerCtorConversion && !param.Pointer
                && IsCxxRecord(param.TypeName))
            {
                // Only a sibling every OTHER argument fits: pointer -> bool here is all that excludes it.
                const FunctionSymbol* boolSibling = nullptr;
                for (const auto& [otherArgs, other] : resolvedCandidate)
                {
                    const auto& otherParams = other.Parameters;
                    if (i >= otherParams.size() || i >= otherArgs.size()) continue;
                    const TypeAndValue& otherParam = otherParams[i];
                    if (otherParam.Pointer || otherParam.ElemPointer
                        || ResolveTypeAlias(otherParam.TypeName) != "bool")
                        continue;
                    std::vector<NamedVariable> probeArgs = otherArgs;
                    NamedVariable asBool;
                    asBool.Primary = llvm::ConstantInt::getTrue(*context);
                    asBool.BaseType = asBool.Primary->getType();
                    asBool.TypeAndValue.TypeName = "bool";
                    asBool.InferSourceTypeName = "bool";
                    asBool.IsRvalue = true;
                    probeArgs[i] = std::move(asBool);
                    const std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> one = {
                        { std::move(probeArgs), other } };
                    if (!ComputeOverloadFunction(one).second.Parameters.empty())
                    {
                        boolSibling = &other;
                        break;
                    }
                }
                if (boolSibling != nullptr)
                {
                    LogErrorMessage("cannot pass this pointer to '{}': C++ would call '{}' "
                                    "(pointer -> bool beats the converting constructor of '{}'), but "
                                    "CFlat call arguments do not convert a pointer to bool; compare "
                                    "it with nullptr, or construct '{}' explicitly",
                                    { diagnosticFunctionName, spellCandidate(*boolSibling),
                                      DisplayCxxClassName(param.TypeName),
                                      DisplayCxxClassName(param.TypeName) });
                    continue;
                }
            }
            // A derived value into a base with a ctor template: clang's copy-init picks the ctor (an
            // exact `template <class T> B(const T&)` beats the slicing copy); ranking stays derived-to-base.
            if (!candidate.IsCxx && !param.Pointer && !param.IsAlias && !param.IsRvalueRef
                && !matched[i].TypeAndValue.Pointer && IsCxxRecord(matched[i].TypeAndValue.TypeName)
                && IsCxxBaseOf(param.TypeName, matched[i].TypeAndValue.TypeName)
                && CflatClassParamCopyInitsByCtorTemplate(matched[i], param))
            {
                std::string refusal;
                if (ConvertThroughCxxConvertingCtor(matched[i], param.TypeName, nullptr, refusal)
                    != CxxConvertingCtorResult::Converted)
                    LogErrorMessage("cannot pass this expression to '{}'; {}",
                                    { diagnosticFunctionName,
                                      refusal.empty() ? std::string("no conversion") : refusal });
                continue;
            }
            if (!CanImplicitlyConstructCxxClass(matched[i], candidate.Parameters[i],
                cxxByValueParam || cxxIndirectValueParam, candidates.size() > 1))
            {
                // The ranking's ctor-template copy-init: build the parameter as `T v = arg;` does.
                if (!candidate.IsCxx
                    && CflatClassParamCopyInitsByCtorTemplate(matched[i], candidate.Parameters[i]))
                {
                    std::string refusal;
                    const auto verdict = ConvertThroughCxxConvertingCtor(
                        matched[i], candidate.Parameters[i].TypeName, nullptr, refusal);
                    if (verdict != CxxConvertingCtorResult::Converted)
                        LogErrorMessage("cannot pass this expression to '{}'; {}",
                                        { diagnosticFunctionName,
                                          refusal.empty() ? std::string("no conversion") : refusal });
                    continue;
                }
                // CXXCALL2: an early-moved `move x` converts at its own position.
                if (candidate.IsCxx && matched[i].CxxEarlyCopySlot != nullptr && matched[i].IsExplicitMove
                    && RetargetCxxEarlyMoveSlotToScalar(matched[i], candidate.Parameters[i]))
                    continue;
                // Conversion-OPERATOR direction, selected by the same rank above.
                if (!matched[i].TypeAndValue.Pointer
                    && !CxxConversionOperatorTo(matched[i].TypeAndValue.TypeName,
                        candidate.Parameters[i], false, nullptr, nullptr, nullptr,
                        &matched[i].TypeAndValue).empty()
                    && !ApplyCxxConversionOperator(matched[i], candidate.Parameters[i], false))
                    LogErrorMessage("cannot materialize implicit C++ class argument for '{}'",
                                    { diagnosticFunctionName });
                continue;
            }
            // A deleted converting constructor of a by-value class parameter: clang copy-initializes.
            if (!candidate.Parameters[i].Pointer && !matched[i].TypeAndValue.Pointer
                && IsCxxRecord(candidate.Parameters[i].TypeName)
                && IsCxxRecord(matched[i].TypeAndValue.TypeName)
                && matched[i].TypeAndValue.TypeName != candidate.Parameters[i].TypeName
                && HasDeletedConvertingCtor(candidate.Parameters[i].TypeName))
            {
                std::string refusal;
                const auto verdict = ConvertThroughCxxConvertingCtor(
                    matched[i], candidate.Parameters[i].TypeName, nullptr, refusal);
                if (verdict == CxxConvertingCtorResult::Converted) continue;
                if (verdict == CxxConvertingCtorResult::Refused)
                {
                    LogErrorMessage("cannot pass this expression to '{}'; {}",
                                    { diagnosticFunctionName, refusal });
                    continue;
                }
            }
            // CXXCALL: an early-moved `move x` converts into this parameter at its own position.
            if (candidate.IsCxx && matched[i].CxxEarlyCopySlot != nullptr && matched[i].IsExplicitMove
                && RetargetCxxEarlyMoveSlot(matched[i], candidate.Parameters[i], candidates.size() > 1))
                continue;
            if (!MaterializeImplicitCxxClassArgument(matched[i], candidate.Parameters[i], nullptr,
                                                      candidates.size() > 1))
                LogErrorMessage("cannot materialize implicit C++ class argument for '{}'",
                                { diagnosticFunctionName });
        }

        // convert parameter to vector of llvm::value*
        for (size_t i = 0; i < arguments.size() && i < candidate.Parameters.size(); ++i)
        {
            const auto& param = candidate.Parameters[i];
            const auto& source = arguments[i];
            // An alias-return result may name a borrow or a temp at runtime, so an owning sink
            // cannot determine whether it owns the selected value.
            std::string aliasCallee;
            const std::string sourceBinding = !source.TypeAndValue.VariableName.empty()
                ? source.TypeAndValue.VariableName : source.CallerName;
            const auto* binding = FindLiveNamedVariable(sourceBinding);
            bool sourceIsAlias = false;
            if (binding != nullptr)
                sourceIsAlias = binding->IsAliasBorrow && binding->IsAliasReturnBorrow;
            else
                sourceIsAlias = (source.IsAliasBorrow && source.IsAliasReturnBorrow)
                    || IsAliasReturnResult(source.Primary, &aliasCallee);
            // A by-value C++-holder parameter is built member-wise and MOVES its uncopyable fields.
            const bool holderConsumes = !param.Pointer && i < candidate.Recipe.paramSlots.size()
                && candidate.Recipe.paramSlots[i].kind == AbiSlot::ByVal
                && HasForeignNontrivialCxxField(param.TypeName) && !IsCopyableType(param.TypeName);
            if (functionName != "operator=" && IsOwningValueType(param.TypeName)
                && (OwningSinkConsumesConcrete(param) || param.IsMove || holderConsumes)
                && sourceIsAlias)
            {
                const std::string fallbackName = aliasCallee.empty() ? std::string("<expression>") : aliasCallee;
                const std::string sourceName = !source.CallerName.empty() ? source.CallerName
                    : !source.TypeAndValue.VariableName.empty() ? source.TypeAndValue.VariableName : fallbackName;
                // Steer to '.copy()' only when the type has one; otherwise to the owner.
                if (IsCopyableType(ResolveTypeAlias(source.TypeAndValue.TypeName)))
                    LogErrorMessage(
                        "cannot store an 'alias' value '{}' into an owning parameter; it borrows storage it does not own and would dangle. Use '.copy()' for an independent owned copy.",
                        { sourceName });
                else
                    LogErrorMessage(
                        "cannot store an 'alias' value '{}' into an owning parameter; it borrows storage it does not own and would dangle. '{}' cannot be copied, so pass the value it borrows from with 'move' instead.",
                        { sourceName, SpellType(*this, source.TypeAndValue) });
            }
        }
        // `move x` into a by-value parameter of a trivially copyable C++ class: clang's pick for
        // std::move(x) constructs a temporary the byte-copying argument path then passes.
        for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
        {
            const auto& param = candidate.Parameters[i];
            if (!matched[i].IsExplicitMove || param.Pointer || param.IsAlias || param.IsRvalueRef
                || param.TypeName != matched[i].TypeAndValue.TypeName)
                continue;
            std::string refusal;
            const std::string sourceName = matched[i].CallerName.empty()
                ? matched[i].TypeAndValue.VariableName : matched[i].CallerName;
            if (!MaterializeTrivialCxxExplicitMove(matched[i], sourceName, refusal)
                && !refusal.empty())
                LogError(refusal);
        }
        std::optional<AbiRecipe> variadicCallRecipe;
        bool variadicCallAbiAttempted = false;
        std::vector<llvm::Value*> argList;
        // A by-value param an 'alias' return can hand back is passed as a pointer to a caller-owned
        // copy slot (ParamIsAliasReturnSlot), so the result points into this frame. A slot holding
        // a temporary is that temporary's only owner; the post-call handoff settles who frees it.
        struct AliasSlotArg
        {
            llvm::Value* Slot;
            std::string TypeName;
            bool Temp;
            std::vector<llvm::Value*> AncestorSlots;
            std::vector<std::pair<llvm::Value*, llvm::Value*>> AncestorOwners; // see AliasReturnTempSlot
        };
        std::vector<AliasSlotArg> aliasSlots;
        std::vector<llvm::Value*> aliasOriginRoots; // named storage the alias-slot arguments share
        RecordReceiverCallResolution(receiverCallSite, functionName, candidate.UniqueName);
        if (symbolSink_ != nullptr && receiverCallSite != nullptr)
        {
            std::string targetName = candidate.SourceName;
            if (candidate.IsMethod && !candidate.Parameters.empty())
            {
                const size_t dot = targetName.rfind('.');
                const std::string memberName = targetName.substr(
                    dot == std::string::npos ? 0 : dot + 1);
                targetName = candidate.Parameters.front().TypeName + "." + memberName;
            }
            auto* site = static_cast<antlr4::tree::ParseTree*>(
                const_cast<void*>(receiverCallSite));
            if (auto* name = PreviousTerminal(site); name != nullptr)
            {
                const size_t dot = targetName.rfind('.');
                const std::string shortName = targetName.substr(
                    dot == std::string::npos ? 0 : dot + 1);
                if (name->getText() == shortName)
                {
                    auto* token = name->getSymbol();
                    symbolSink_->RegisterResolvedCall(GetSourceFilePath(),
                        (int)token->getLine(), (int)token->getCharPositionInLine(),
                        (int)token->getText().size(), targetName);
                }
            }
        }
        // #8: a native method on a const receiver must be read-only (inferred from its body).
        if (!matched.empty() && IsNativeReceiverMethod(candidate))
            RefuseConstReceiverMethodCall(candidate, matched.front(), functionName, receiverText);
        auto candParamItr = candidate.Parameters.begin();
        size_t argIndex = 0;
        // Deferred scalar defaults: (matched index, argList position), filled in parameter order below.
        std::vector<std::pair<size_t, size_t>> deferredScalarArgs;
        for (auto& arg : matched)
        {
            if ((arg.CxxDefaultInitIndex == -3 || arg.CxxDefaultInitIndex == -2)
                && arg.Primary == nullptr && arg.Storage == nullptr
                && argIndex < candidate.Parameters.size()
                && !IsForeignNontrivialCxxClass(candidate.Parameters[argIndex].TypeName))
            {
                llvm::Type* placeholderType = GetType(candidate.Parameters[argIndex]);
                deferredScalarArgs.push_back({ argIndex, argList.size() });
                argList.push_back(placeholderType != nullptr
                    ? llvm::PoisonValue::get(placeholderType) : nullptr);
                if (candParamItr != candidate.Parameters.end() - 1) ++candParamItr;
                argIndex++;
                continue;
            }
            // A field of an alias-return local passed as an argument (`use(x.inner)`) reads what it shares;
            // a method receiver (`x.u = ...` lowers to `x.u.reset(...)`) is not a by-value read.
            if ((!arg.FieldName.empty() || !arg.FieldPathText.empty() || !arg.MovePathKey.empty())
                && !(candidate.IsMethod && argIndex == 0) && AliasOriginActiveHere())
            {
                NamedVariable fieldRead = arg;
                if (fieldRead.IdentifierLine <= 0)
                {
                    fieldRead.IdentifierLine = static_cast<int>(currentLine);
                    fieldRead.IdentifierColumn = static_cast<int>(currentColumn);
                }
                NoteAliasOriginRead(fieldRead);
            }
            // Variadic arguments past the declared parameter list must not be dispatched
            // through pointer-parameter logic (candParamItr points at the last declared
            // param, which for printf is 'ptr %fmt' - causing all variadic args to be
            // pushed as storage/GEP addresses instead of loaded values).
            bool inVariadicRange = candidate.Variadic && argIndex >= candidate.Parameters.size();

            // A substituted generic closure type can keep its signature in TypeName alone.
            // Check named function arguments after overload selection to report the binding error.
            if (!inVariadicRange && IsEncodedClosureType(candParamItr->TypeName))
            {
                if (auto* namedFunction = llvm::dyn_cast_or_null<llvm::Function>(arg.Primary))
                {
                    const FunctionSymbol* selected = arg.CallerName.empty()
                        ? nullptr : NamedFunctionOverloadForFuncPtr(arg.CallerName, *candParamItr);
                    if (selected != nullptr)
                    {
                        arg.Primary = selected->Function;
                    }
                    else if (const FunctionSymbol* symbol = FindSymbolForFunction(namedFunction))
                    {
                        const TypeAndValue actual = FuncPtrSigOfSymbol(*symbol);
                        if (FuncPtrSignaturesProvablyDiffer(
                                AliasAlignedCallbackSig(actual, *candParamItr), *candParamItr)
                            && !FuncPtrFewerParamsCanAdapt(actual, *candParamItr))
                        {
                            const std::string bindingName = arg.CallerName.empty()
                                ? symbol->UniqueName : arg.CallerName;
                            const std::string mismatch = DescribeFuncPtrBindMismatch(
                                bindingName, actual, *candParamItr, /*compareReturnOwnership*/ true);
                            if (!mismatch.empty()) LogError(mismatch);
                        }
                    }
                }
            }

            if (!inVariadicRange && !(candidate.IsMethod && argIndex == 0)
                && argIndex < candidate.Parameters.size()
                && candidate.Parameters[argIndex].Pointer
                && !candidate.Parameters[argIndex].IsAlias
                && !candidate.Parameters[argIndex].IsRvalueRef
                && !candidate.Parameters[argIndex].IsInterface
                && !arg.TypeAndValue.Pointer && arg.IsNormalizedCxxXvalue
                && IsCxxRecord(arg.TypeAndValue.TypeName)
                && arg.TypeAndValue.TypeName == candidate.Parameters[argIndex].TypeName
                && !HasImplicitClassPointerConversion(arg.TypeAndValue.TypeName,
                    candidate.Parameters[argIndex].TypeName,
                    candidate.Parameters[argIndex].PointeeConstBit()))
            {
                const std::string parameterName = candidate.Parameters[argIndex].VariableName.empty()
                    ? std::to_string(argIndex) : candidate.Parameters[argIndex].VariableName;
                LogError(std::format(
                    "cannot pass C++ class xvalue '{}' to pointer parameter '{}' of '{}'",
                    DisplayCxxClassName(arg.TypeAndValue.TypeName),
                    parameterName, diagnosticFunctionName));
            }
            bool nativeConstRefused = false;
            // A const C/C++ global's address, or a C global's const-pointee pointer, into a C header
            // function: the C-object refusal below names the global.
            const bool cGlobalAddressArgument = candidate.IsCInteropDeclaration && !candidate.IsCxx
                && arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()
                && [&] {
                       auto* g = llvm::dyn_cast<llvm::GlobalVariable>(llvm::getUnderlyingObject(arg.Primary));
                       if (IsConstHeaderGlobal(g)) return true;
                       auto* load = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
                       g = load != nullptr ? llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()) : nullptr;
                       return g != nullptr && cGlobalSymbols_.count(g->getName().str()) != 0
                           && arg.TypeAndValue.PointeeConstBit();
                   }();
            // #6: a native argument whose pointee const the parameter would discard. A parsed C
            // parameter compares its exact spelled levels; an unparsed one falls back to the C-origin flag.
            if (!candidate.IsCxx && !inVariadicRange && !(candidate.IsMethod && argIndex == 0)
                && argIndex < candidate.Parameters.size() && !cGlobalAddressArgument)
            {
                const TypeAndValue& param = candidate.Parameters[argIndex];
                const bool arrayDecay = arg.TypeAndValue.ConstArraySize > 0 && !arg.TypeAndValue.Pointer;
                llvm::Value* passed = ArgumentPointerValue(arg);
                // A whole const object bound to a mutable `alias T` parameter (#16).
                if (param.IsAlias && !param.Pointer && !param.IsConstObject() && arg.Storage != nullptr)
                    if (auto bound = FindConstObjectRoot(arg.Storage); bound.has_value())
                        LogError(std::format(
                            "cannot take a mutable pointer to '{}': it is declared const", bound->Name));
                const TypeAndValue& target = param;
                std::string from, to;
                // A function-type parameter: its pointee consts must match exactly (no conversion).
                if (FuncPtrPointeeConstDiffers(FuncPtrValueSignature(arg), param, from, to))
                {
                    nativeConstRefused = true;
                    LogError(std::format(
                        "cannot pass argument {} ('{}') to parameter '{}' ('{}'): the conversion "
                        "discards const", candidate.IsMethod ? argIndex : argIndex + 1, from,
                        param.VariableName, to));
                }
                // `&L` of a whole const object is #16; an array decaying to its element pointer is #6.
                const auto root = passed != nullptr && !arrayDecay ? FindConstObjectRoot(passed) : std::nullopt;
                const TypeAndValue& source = arg.HasOriginalArgumentType
                    ? arg.OriginalArgumentType : arg.TypeAndValue;
                if (ConversionDiscardsConst(passed,
                        source,
                        target, from, to, ParameterHasExactLevels(candidate, param),
                        !IsTypeParameterSpelledParameter(candidate, param)))
                {
                    nativeConstRefused = true;
                    if (root.has_value() && root->Storage == passed)
                        LogError(std::format("cannot take a mutable pointer to '{}': it is declared const",
                            root->Name));
                    else
                        LogError(std::format(
                            "cannot pass argument {} ('{}') to parameter '{}' ('{}'): the conversion "
                            "discards const", candidate.IsMethod ? argIndex : argIndex + 1, from,
                            param.VariableName, to));
                }
            }
            // A C header function's mutable pointer parameter must not receive read-only C storage
            // (a `const` C global, or a pointer to a const pointee); clang only warns (T183).
            // CFlat-source prototypes carry no pointee const, so they are not judged.
            // A native #6 refusal above already names the discarded const.
            // The const global's own storage is the parameter's first pointee level (`int *const *`
            // takes `int *const a[2]`); a const pointee is its innermost one.
            std::string objectName;
            bool storageAddress = false;
            if (!nativeConstRefused && candidate.IsCInteropDeclaration && !candidate.IsCxx && !inVariadicRange && argIndex < candidate.Parameters.size()
                && candidate.Parameters[argIndex].Pointer
                && !candidate.Parameters[argIndex].IsFunctionPointer
                && IsCConstObjectArgument(arg, &objectName, &storageAddress)
                && (storageAddress
                    ? (candidate.Parameters[argIndex].ConstMask & TypeAndValue::ConstBitAt(
                          candidate.Parameters[argIndex].ValuePointerDepth() - 1)) == 0
                    : !candidate.Parameters[argIndex].PointeeConstBit()))
            {
                const std::string sourceName = !arg.CallerName.empty() ? arg.CallerName
                    : !objectName.empty() ? objectName
                    : arg.TypeAndValue.VariableName.empty()
                        ? "<argument>" : arg.TypeAndValue.VariableName;
                LogError(std::format(
                    "cannot pass const C object argument {} ('{}') to mutable pointer parameter "
                    "'{}': it is read-only C storage, so the parameter could write through it",
                    argIndex + 1, sourceName, candidate.Parameters[argIndex].VariableName));
            }
            // A constructor wrapper's destination is the slot it is constructing: writable.
            if (candidate.IsCxx && !inVariadicRange
                && !(candidate.IsMethod && argIndex == 0 && candidate.CxxConst)
                && argIndex < candidate.Parameters.size() && !IsConstructingStorage(arg.Primary))
            {
                const TypeAndValue& param = candidate.Parameters[argIndex];
                const TypeAndValue& source = arg.TypeAndValue;
                TypeAndValue decayedSource = source;
                const bool fixedArraySource = source.ConstArraySize > 0 && !source.Pointer
                    && !source.ElemPointer && !source.IsArrayView && !source.IsFunctionPointer
                    && !source.IsInterface;
                if (fixedArraySource)
                {
                    decayedSource.Pointer = true;
                    if (decayedSource.PointerDepth == 0) decayedSource.PointerDepth = 1;
                    decayedSource.ConstArraySize = 0;
                }
                auto constRelation = CxxCandidatePointeeConstRelation(
                    candidate, argIndex, arg, param);
                // Primitive array decay to `void*` is an object-pointer conversion too, but the
                // class-only fallback in CxxCandidatePointeeConstRelation cannot classify it.
                if (constRelation == CxxPointeeConstRelation::Unrelated && fixedArraySource
                    && candidate.IsCxx && param.Pointer && param.TypeName == "void"
                    && !param.ElemPointer && !param.IsAlias && !param.IsRvalueRef
                    && !param.IsFunctionPointer && param.PointerDepth <= 1)
                {
                    bool targetConst = param.PointeeConstBit();
                    const std::string spelling = CxxReferenceParameterSpelling(candidate, argIndex);
                    if (const size_t star = spelling.find('*');
                        star != std::string::npos && spelling.find('*', star + 1) == std::string::npos
                        && spelling.find_first_of("&()[") == std::string::npos)
                    {
                        const std::string referent = " " + spelling.substr(0, star) + " ";
                        targetConst = referent.find(" const ") != std::string::npos;
                    }
                    if (decayedSource.PointeeConstBit() != targetConst)
                        constRelation = decayedSource.PointeeConstBit()
                            ? CxxPointeeConstRelation::Drops : CxxPointeeConstRelation::Adds;
                    else
                        constRelation = CxxPointeeConstRelation::Same;
                }
                if (constRelation == CxxPointeeConstRelation::Drops)
                {
                    const std::string sourceName = !arg.CallerName.empty()
                        ? arg.CallerName : source.VariableName.empty()
                            ? "<argument>" : source.VariableName;
                    std::string cxxGlobalName;
                    const bool cxxConstSource = source.CxxSpelledCvrQualifier
                        || IsCxxRecord(ResolveTypeAlias(source.TypeName))
                        || (IsCConstObjectArgument(arg, &cxxGlobalName)
                            && !cxxGlobalName.empty())
                        || arg.Storage == nullptr;
                    LogError(CxxConstPointerArgumentError(argIndex + 1, sourceName,
                        param.VariableName, cxxConstSource));
                }
                else if (candidate.IsCxx && CxxDeepCvrAddRefused(arg.TypeAndValue,
                        arg.TypeAndValue.PointeeConstMask() | (CxxArgumentPointeeConst(arg) ? 1u : 0u),
                        param, CxxReferenceParameterSpelling(candidate, argIndex)))
                {
                    const std::string spelled = CxxReferenceParameterSpelling(candidate, argIndex);
                    LogError(std::format(
                        "cannot pass argument {} ('{}') to parameter '{}' ('{}'): volatile or restrict is "
                        "added at a pointer level not under const [conv.qual]",
                        argIndex + 1, arg.CallerName.empty() ? std::string("<argument>") : arg.CallerName,
                        param.VariableName, spelled.empty() ? SpellType(*this, param) : spelled));
                }
                else if (CxxDeepClassPointerArgInvalid(candidate, argIndex, arg, param))
                {
                    const std::string spelled = CxxReferenceParameterSpelling(candidate, argIndex);
                    LogError(std::format(
                        "cannot pass argument {} of type '{}' to C++ parameter '{}' of type '{}': a "
                        "multi-level pointer converts only to the same class, adding const only as "
                        "[conv.qual] allows", argIndex + 1, SpellType(*this, source),
                        param.VariableName, spelled.empty() ? SpellType(*this, param) : spelled));
                }
            }

            // An owning value rvalue has no named owner that can survive the C vararg boundary.
            // The pointer ledger covers owning pointer returns/new; by-value owning returns use
            // the same value identity ledger plus the owning-struct type test. Keep string values
            // on the existing representation-based diagnostic below so its message is unchanged.
            bool argIsUnbound = arg.Storage == nullptr
                && FindVariableStorage(arg.CallerName).Storage == nullptr;
            bool argIsStringValue = arg.Primary != nullptr
                && arg.Primary->getType() == llvm::StructType::getTypeByName(*context, "string");
            bool argIsOwningValueRValue = argIsUnbound && arg.FieldName.empty()
                && !arg.TypeAndValue.Pointer
                && (arg.IsOwningStruct || IsOwningValueStructValue(arg.Primary)
                    || (arg.IsOwningString && !argIsStringValue
                        && arg.TypeAndValue.TypeName != "string"));

            std::string argCxxClassName = arg.TypeAndValue.TypeName;
            if (argCxxClassName.empty())
                if (auto* argStruct = llvm::dyn_cast_or_null<llvm::StructType>(
                        arg.Primary != nullptr ? arg.Primary->getType() : arg.BaseType))
                    argCxxClassName = argStruct->getName().str();
            if (inVariadicRange && !arg.TypeAndValue.Pointer
                && !argCxxClassName.empty()
                && IsForeignNontrivialCxxClass(argCxxClassName))
            {
                LogError(std::format(
                    "cannot pass non-trivial C++ class '{}' to the variadic '{}' slot of '{}'; "
                    "bind it to an owner before passing it",
                    DisplayCxxClassName(argCxxClassName), "...", diagnosticFunctionName));
                return nullptr;
            }

            if (inVariadicRange
                && (arg.IsExplicitMove || IsOwningPtrTempValue(arg.Primary)
                    || argIsOwningValueRValue))
            {
                LogErrorMessage(
                    "cannot pass an owning value to the variadic '{}' slot of '{}'; bind the "
                    "value to an owner first", { "...", diagnosticFunctionName });
                return nullptr;
            }

            // C++ aggregate varargs need the call-site arrangement: the declaration recipe only
            // describes fixed parameters, while Clang classifies each extra argument by target ABI.
            // C externs and CFlat-bodied variadics keep their existing paths.
            const bool calleeIsCExtern = candidate.External && !candidate.IsCxx && !candidate.HasCFlatBody;
            const std::string aggregateName = inVariadicRange && (candidate.IsCxx || calleeIsCExtern)
                ? AggregateVariadicArgumentType(arg) : std::string{};
            if (!aggregateName.empty() && candidate.IsCxx)
            {
                if (!variadicCallAbiAttempted)
                {
                    variadicCallAbiAttempted = true;
                    cflat_cinterop::RawAbi callAbi;
                    std::string requestError;
                    if (RequestCxxVariadicCallAbi(candidate, matched, callAbi, requestError))
                    {
                        std::vector<TypeAndValue> callParams = candidate.Parameters;
                        for (size_t i = candidate.Parameters.size(); i < matched.size(); ++i)
                        {
                            TypeAndValue type = matched[i].TypeAndValue;
                            if (type.TypeName.empty() && matched[i].Primary != nullptr)
                            {
                                llvm::Type* valueType = matched[i].Primary->getType();
                                if (valueType->isIntegerTy(1)) type.TypeName = "bool";
                                else if (auto* integer = llvm::dyn_cast<llvm::IntegerType>(valueType))
                                {
                                    const unsigned width = integer->getBitWidth();
                                    type.TypeName = width <= 32 ? "int" : width <= 64 ? "i64" : "i128";
                                }
                                else if (valueType->isFloatTy()) type.TypeName = "float";
                                else if (valueType->isDoubleTy()) type.TypeName = "double";
                            }
                            callParams.push_back(std::move(type));
                        }
                        AbiRecipe recipe;
                        std::string mismatch;
                        CxxAbiPlanScope abiPlan(*this, &callAbi, &mismatch);
                        if (BuildAbiRecipeFromClangPlan(
                                diagnosticFunctionName, callAbi, candidate.ReturnType,
                                callParams, recipe))
                            variadicCallRecipe = std::move(recipe);
                        else if (verbose)
                            std::cout << std::format(
                                "[verbose] C++ variadic call ABI for '{}' unavailable: {} "
                                "plan slots, {} call parameters{}\n",
                                diagnosticFunctionName, callAbi.params.size(), callParams.size(),
                                mismatch.empty() ? std::string() : ", " + mismatch);
                    }
                    else if (verbose && !requestError.empty())
                        std::cout << std::format(
                            "[verbose] C++ variadic call ABI request for '{}' unavailable: {}\n",
                            diagnosticFunctionName, requestError);
                }
            }
            if (!aggregateName.empty() && !variadicCallRecipe.has_value())
            {
                LogError(std::format(
                    "cannot pass aggregate value of type '{}' to the variadic '...' slot of {} "
                    "'{}'; pass a pointer or a scalar instead",
                    DisplayCxxClassName(aggregateName), candidate.IsCxx ? "C++" : "C",
                    diagnosticFunctionName));
                return nullptr;
            }

            // Array-view parameter gate (raw-pointer, interface-value and element axes), shared
            // with the virtual-dispatch door. Placed before the binding branches because an
            // array-view param has Pointer=true and is handled by the pointer branch below.
            if (!inVariadicRange)
                RejectArrayViewParamBinding(arg, *candParamItr, diagnosticFunctionName);

            if (!inVariadicRange && IsImplicitPrimitiveToPointer(
                    *candParamItr, arg, arg.Primary) && !candidate.IsCxx)
            {
                LogError(DescribeImplicitPrimitiveToPointer(
                    *candParamItr, arg, arg.Primary, "pass",
                    std::format("parameter '{}' of '{}'", candParamItr->VariableName,
                                diagnosticFunctionName)));
                return nullptr;
            }

            // Closure SHAPE gate (value vs pointer vs view), shared with virtual dispatch.
            // Hoisted above the binding branches: it judges the pair, not one binding arm.
            if (!inVariadicRange && !candParamItr->IsInterface
                && RejectFuncPtrShapeMismatch(arg, *candParamItr))
                return nullptr;

            // Desugared spelling of the same rule as the builtin `unique IFace` parameter below:
            // an owning wrapper would free a STACK address at scope exit.
            if (!inVariadicRange && IsStackValueToCoreUniqueInterface(arg, *candParamItr))
            {
                LogErrorMessage(
                    "call to '{}': cannot pass a stack value to {} interface parameter '{}' - "
                    "it takes ownership and frees the object at scope exit, so the source must be "
                    "a heap '{}' (or a '{}' of an owned interface value), not a stack value",
                    { diagnosticFunctionName, "unique", candParamItr->VariableName, "new", "move" });
                return nullptr;
            }

            const std::string cxxReferenceSpelling = candidate.IsCxx
                ? CxxReferenceParameterSpelling(candidate, argIndex) : std::string();
            const bool cxxNullptrReference = !inVariadicRange && candidate.IsCxx
                && (candParamItr->IsCxxNullptrT || CxxSpellingIsNullptrT(cxxReferenceSpelling))
                && cxxReferenceSpelling.find('&') != std::string::npos;
            CxxReferenceKind cxxReferenceKind = CxxReferenceKind::None;
            CxxSpellingWithoutRef(cxxReferenceSpelling, &cxxReferenceKind);
            if (!inVariadicRange && cxxNullptrReference)
            {
                auto nullptrParam = *candParamItr;
                nullptrParam.IsCxxNullptrT = true;
                argList.push_back(cxxReferenceSpelling.find("&&") != std::string::npos
                    ? LowerRvalueRefArg(arg, nullptrParam, true)
                    : LowerAliasByPointerArg(arg, nullptrParam));
            }
            else if (!inVariadicRange && candParamItr->IsRvalueRef)
            {
                argList.push_back(LowerRvalueRefArg(arg, *candParamItr, candidate.IsCxx));
            }
            // A blessed unique<IFace> wrapper is not an implementor: borrow the fat value it
            // holds through get() rather than boxing the wrapper struct itself.
            else if (!inVariadicRange && candParamItr->IsInterface && !candParamItr->IsArrayView
                && !arg.TypeAndValue.IsInterface
                && IsCoreUniqueToRawPointer(arg, *candParamItr))
            {
                argList.push_back(CreateCoreUniqueRawPointerCall(arg, *candParamItr,
                                                                  candidate.IsCxx));
            }
            // An 'IA[]' parameter is a THIN view over fat elements, never a fat value itself, so
            // nothing binds to it by boxing - the declarator door excludes views the same way.
            // A null constant (or an all-unnamed join) then binds as the null view it is,
            // instead of boxing a class named ''.
            else if (!inVariadicRange && candParamItr->IsInterface && !candParamItr->IsArrayView
                     && !arg.TypeAndValue.IsInterface)
            {
                // A `unique` interface param takes ownership and frees its boxed object at scope
                // exit. A struct VALUE source would box a STACK address as the data pointer, so
                // that teardown would free a stack address (heap corruption). Only a heap pointer
                // (`new`) may transfer ownership here. Gated on IsUnique, not IsMove: a borrow
                // `list<IShape>::add(move T value)` is a move param but does not own, so a stack
                // value bound to it stays legal.
                if (candParamItr->IsUnique && !arg.TypeAndValue.Pointer)
                {
                    LogErrorMessage(
                        "call to '{}': cannot pass a stack value to {} interface parameter '{}' - "
                        "it takes ownership and frees the object at scope exit, so the source must be "
                        "a heap '{}' (or a '{}' of an owned interface value), not a stack value",
                        { diagnosticFunctionName, "unique", candParamItr->VariableName, "new", "move" });
                    return nullptr;
                }
                // A pointer-shaped source (`T**`, `T[]`, `T[N]`, simd) is not an instance of its
                // element class, so boxing it would attach that class's vtable to the wrong storage.
                std::string argShape = DescribePointerShapedInterfaceSource(arg.TypeAndValue);
                if (!argShape.empty())
                {
                    LogRawError(FormatPointerShapedInterfaceUpcastError(
                        argShape, SpellType(*this, arg.TypeAndValue), SpellType(*this, *candParamItr)));
                    return nullptr;
                }
                // Derive struct name from TypeName if available, else from BaseType
                std::string structName = arg.TypeAndValue.TypeName;
                if (structName.empty() && arg.BaseType)
                {
                    if (auto* st = llvm::dyn_cast<llvm::StructType>(arg.BaseType))
                        structName = st->getName().str();
                }

                // Build fat value: vtable + data ptr -> {i8*, i8*} by value
                auto vtable = GetOrCreateVTable(structName, candParamItr->TypeName);
                llvm::Value* dataPtr = nullptr;
                if (arg.TypeAndValue.Pointer)
                {
                    // struct* -> interface*: data ptr IS the pointer value (not the alloca of the pointer).
                    dataPtr = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                }
                else if (arg.Storage != nullptr)
                {
                    dataPtr = arg.Storage;
                }
                else
                {
                    // Materialize a pointer to the struct value
                    auto structTy = arg.BaseType ? arg.BaseType : GetType(arg.TypeAndValue);
                    // Defensive: a hand-built NamedVariable with no BaseType and no resolvable
                    // TypeName yields a null/void type here; allocating it would crash LLVM.
                    // Report the bad call instead of forging an invalid alloca.
                    if (structTy == nullptr || structTy->isVoidTy())
                    {
                        LogErrorMessage(
                            "call to '{}': argument {} (interface parameter '{}') has no resolved type",
                            { diagnosticFunctionName, std::to_string(argIndex), candParamItr->VariableName });
                        return nullptr;
                    }
                    auto tempAlloca = AllocaAtEntry(structTy, nullptr);
                    builder->CreateStore(arg.Primary, tempAlloca);
                    dataPtr = tempAlloca;
                }
                argList.push_back(BuildInterfaceFatValue(vtable, dataPtr));
            }
            else if (!inVariadicRange && candParamItr->IsInterface && arg.TypeAndValue.IsInterface)
            {
                // Interface -> interface: pass fat struct by value, re-boxing on an upcast
                llvm::Value* val = arg.Primary ? arg.Primary : LoadArgStorage(arg);
                argList.push_back(ReboxInterfaceIfNeeded(val, arg.TypeAndValue.TypeName, candParamItr->TypeName));
            }
            else if (!inVariadicRange && (candParamItr->IsCxxRefToPointer
                || (candidate.IsCxx && cxxReferenceKind == CxxReferenceKind::RefToPointer)))
            {
                TypeAndValue pointerRefParam = *candParamItr;
                if (candidate.IsCxx && !cxxReferenceSpelling.empty())
                {
                    const bool pointeeConst = (pointerRefParam.ConstMask & 1u) != 0;
                    const bool hasPointerSpelling = cxxReferenceSpelling.find('*') != std::string::npos;
                    const bool constPointerReference = CxxParamIsConstPointerReference(
                        cxxReferenceSpelling, pointerRefParam);
                    pointerRefParam.DropCxxRef();
                    pointerRefParam.IsCxxRefToPointer = true;
                    pointerRefParam.IsAlias = true;
                    pointerRefParam.MarkCxxRef();
                    pointerRefParam.SetPointeeConstBit(hasPointerSpelling
                        ? CxxSpellingHasConstPointee(cxxReferenceSpelling) : pointeeConst);
                    pointerRefParam.SetCxxConstRef(constPointerReference);
                }
                const bool allowPointerRefTemporary = candidate.UniqueName.starts_with("__cflat_tpl_");
                const size_t arrayClose = cxxReferenceSpelling.find(")[");
                const size_t arrayOpen = arrayClose == std::string::npos
                    ? std::string::npos : cxxReferenceSpelling.rfind('(', arrayClose);
                const bool pointerToArrayReference = arrayOpen != std::string::npos
                    && cxxReferenceSpelling.substr(arrayOpen + 1,
                        arrayClose - arrayOpen - 1).find('*') != std::string::npos;
                if (candidate.IsCxx && pointerToArrayReference && IsCxxNullTypedArgument(arg))
                {
                    llvm::Type* pointerType = GetType(pointerRefParam);
                    if (pointerType == nullptr || !pointerType->isPointerTy())
                    {
                        LogError(std::format("cannot materialize null pointer-to-array reference argument '{}'",
                                             candParamItr->VariableName));
                        return nullptr;
                    }
                    auto* temporary = AllocaAtEntry(pointerType, nullptr, "cxx.arrayptrref.arg");
                    builder->CreateStore(llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(pointerType)), temporary);
                    argList.push_back(temporary);
                }
                else
                    argList.push_back(LowerAliasByPointerArg(arg, pointerRefParam, false,
                                                              allowPointerRefTemporary));
            }
            else if (TypeAndValue pointerBoolReferent;
                     !inVariadicRange && candidate.IsCxx
                     && (arg.TypeAndValue.Pointer || arg.TypeAndValue.IsFunctionPointer
                         || llvm::isa_and_nonnull<llvm::Function>(arg.Primary))
                     && !IsCxxAddressOfReferent(arg, "bool")
                     && CxxConstScalarRefReferent(*candParamItr, pointerBoolReferent)
                     && pointerBoolReferent.TypeName == "bool")
            {
                llvm::Value* pointerValue = arg.Primary != nullptr
                    ? arg.Primary : LoadArgStorage(arg);
                llvm::Value* boolValue = builder->CreateIsNotNull(pointerValue, "ptr.to.bool");
                llvm::AllocaInst* temporary = AllocaAtEntry(boolValue->getType(), nullptr);
                builder->CreateStore(boolValue, temporary);
                argList.push_back(temporary);
            }
            else if (!inVariadicRange && candidate.IsCxx
                     && (arg.TypeAndValue.Pointer || arg.TypeAndValue.IsFunctionPointer
                         || (arg.HasOriginalArgumentType && arg.OriginalArgumentType.IsFunctionPointer
                             && arg.OriginalArgumentType.IsThinFnPtr())
                         || llvm::isa_and_nonnull<llvm::Function>(arg.Primary) || arg.IsStringLiteral
                         || (!arg.TypeAndValue.IsArrayView
                             && (arg.TypeAndValue.ConstArraySize > 0
                                 || llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType))))
                     && candParamItr->TypeName == "bool" && !candParamItr->Pointer
                     && !candParamItr->IsAlias && !candParamItr->IsRvalueRef)
            {
                llvm::Value* pointerValue = arg.Primary != nullptr
                    ? arg.Primary : LoadArgStorage(arg);
                argList.push_back(builder->CreateIsNotNull(pointerValue, "ptr.to.bool"));
            }
            else if (TypeAndValue constRefReferent;
                     !inVariadicRange && !arg.TypeAndValue.Pointer
                     && CxxConstScalarRefReferent(*candParamItr, constRefReferent))
            {
                // A C++ `const T&` scalar parameter takes the address of a T-shaped object. An
                // exact-type lvalue hands over its own slot; anything else - a literal, a folded
                // constant, an expression, a narrower value - is converted to T and materialized
                // into a frame temporary. Passing the raw scalar made the callee read an integer
                // as an address.
                argList.push_back(LowerAliasByPointerArg(arg, constRefReferent,
                    /*strictCxxScalarType*/ functionName.starts_with("__cflat_ctor_")));
            }
            else if (!inVariadicRange && candidate.IsCxx && candParamItr->Pointer
                     && !candParamItr->IsAlias && !candParamItr->IsRvalueRef
                     && !arg.TypeAndValue.Pointer && arg.IsNormalizedCxxXvalue
                     && IsCxxRecord(arg.TypeAndValue.TypeName)
                     && arg.TypeAndValue.TypeName == candParamItr->TypeName
                     && HasImplicitClassPointerConversion(arg.TypeAndValue.TypeName,
                         candParamItr->TypeName, candParamItr->PointeeConstBit()))
            {
                llvm::Value* converted = ConvertCxxXvalueToPointer(arg, *candParamItr);
                if (converted == nullptr)
                    LogErrorMessage("cannot lower C++ xvalue conversion to pointer parameter '{}' of '{}'",
                        { candParamItr->VariableName, diagnosticFunctionName });
                argList.push_back(converted);
            }
            // A C++ function-pointer lvalue reference binds the argument's slot, not its code address.
            else if (!inVariadicRange && candidate.IsCxx && candParamItr->IsFunctionPointer
                     && candParamItr->Pointer && candParamItr->IsAlias)
            {
                const bool sourceFunctionPointer = arg.TypeAndValue.IsFunctionPointer
                    || (arg.HasOriginalArgumentType
                        && (arg.OriginalArgumentType.IsFunctionPointer
                            || !arg.OriginalArgumentType.FuncPtrReturnTypeName.empty()
                            || arg.OriginalArgumentType.TypeName == "__c_fn_ptr"));
                if (sourceFunctionPointer && arg.Storage != nullptr)
                    argList.push_back(arg.Storage);
                else
                {
                    llvm::Value* code = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                    llvm::Type* functionPointerType = BuildThinFnPtrType(*candParamItr);
                    if (functionPointerType == nullptr || code == nullptr)
                    {
                        LogErrorMessage("cannot lower function-pointer reference argument '{}' of '{}'",
                            { candParamItr->VariableName, diagnosticFunctionName });
                        return nullptr;
                    }
                    auto* temporary = AllocaAtEntry(functionPointerType, nullptr, "cxx.fnref.arg");
                    builder->CreateStore(code, temporary);
                    argList.push_back(temporary);
                }
            }
            else if (!inVariadicRange && candParamItr->Pointer)
            {
                bool coreUniqueToRawPointer = IsCoreUniqueToRawPointer(arg, *candParamItr);
                if (coreUniqueToRawPointer)
                {
                    llvm::Value* rawPointer = CreateCoreUniqueRawPointerCall(
                        arg, *candParamItr, candidate.IsCxx);
                    if (candidate.IsCxx && rawPointer != nullptr)
                    {
                        TypeAndValue rawSource;
                        rawSource.TypeName = CxxUniquePtrPointee(arg.TypeAndValue.TypeName);
                        if (rawSource.TypeName.empty())
                            rawSource.TypeName = MangledGenericArgument(
                                *this, arg.TypeAndValue.TypeName);
                        rawSource.Pointer = !rawSource.TypeName.empty();
                        rawPointer = AdjustCxxPointerForStore(
                            *candParamItr, rawSource, rawPointer,
                            std::format("parameter '{}' of '{}'", candParamItr->VariableName,
                                        diagnosticFunctionName));
                    }
                    argList.push_back(rawPointer);
                }
                else
                {
                // A 'string' is a {ptr,len} value, not a char*: the lowering below would hand the
                // callee the PAIR's address. Only a variadic candidate reaches here with one (a
                // non-variadic candidate is rejected by overload scoring first).
                bool argIsStringValue = !arg.TypeAndValue.Pointer
                    && (arg.TypeAndValue.TypeName == "string"
                        || (arg.Primary != nullptr
                            && arg.Primary->getType() == llvm::StructType::getTypeByName(*context, "string")));
                if (argIsStringValue && (candParamItr->TypeName == "char" || candParamItr->TypeName == "i8"))
                {
                    LogErrorMessage(
                        "cannot pass '{}' to the '{}' parameter '{}' of '{}': a '{}' is a "
                        "{} value, not a '{}' - the callee would read the pair itself. Pass "
                        "the buffer explicitly with '{}'. An interpolated string literal is a "
                        "'{}': bind it first ({}; {}).",
                        { "string", "char*", candParamItr->VariableName, diagnosticFunctionName, "string",
                          "{ptr,len}", "char*", ".data()", "string", "string s = \"{{x}}\"",
                          "printf(\"%s\", s.data())" });
                    return nullptr;
                }

                // For a non-pointer value passed to a pointer parameter (e.g. a field access
                // used as the 'this' receiver), prefer Storage (the GEP address) over Primary
                // (the pre-loaded value). Primary holds the struct value itself, which would
                // be the wrong type for a pointer parameter.
                // Guard: if Primary is already a pointer value (e.g. loaded from a global ptr),
                // use Primary directly - Storage would be the wrong level of indirection.
                if (IsNullPointerConstantArgument(arg, candidate.IsCxx)
                    && (!candidate.IsCxx || CxxSpellingHasPointerTarget(
                        CxxReferenceParameterSpelling(candidate, argIndex))))
                {
                    if (candidate.IsCxx && IsCxxReferenceParameter(candidate, argIndex)
                        && !CxxReferenceAllowsNullPointerConversion(*candParamItr,
                            CxxReferenceParameterSpelling(candidate, argIndex)))
                        LogError("a null pointer constant cannot bind this C++ reference parameter");
                    llvm::Type* pointerType = nullptr;
                    if (candidate.IsCxx && candParamItr->Pointer
                        && candParamItr->ConstArraySize > 0)
                    {
                        TypeAndValue arrayType = *candParamItr;
                        arrayType.Pointer = false;
                        arrayType.PointerDepth = 0;
                        pointerType = cflat_llvm::PointerTo(GetType(arrayType));
                    }
                    else
                        pointerType = GetType(*candParamItr);
                    if (pointerType == nullptr || !pointerType->isPointerTy())
                    {
                        LogErrorMessage("cannot lower null pointer argument for parameter '{}' of '{}'",
                                        { candParamItr->VariableName, diagnosticFunctionName });
                        return nullptr;
                    }
                    const std::string referenceSpelling = candidate.IsCxx
                        ? CxxReferenceParameterSpelling(candidate, argIndex) : std::string();
                    if (candidate.IsCxx && IsCxxReferenceParameter(candidate, argIndex)
                        && CxxSpellingIsNullptrT(referenceSpelling))
                    {
                        auto* temporary = AllocaAtEntry(pointerType, nullptr, "cxx.nullptrref.arg");
                        builder->CreateStore(llvm::ConstantPointerNull::get(
                            llvm::cast<llvm::PointerType>(pointerType)), temporary);
                        argList.push_back(temporary);
                    }
                    else
                    {
                        argList.push_back(llvm::ConstantPointerNull::get(
                            llvm::cast<llvm::PointerType>(pointerType)));
                    }
                }
                else if (!arg.TypeAndValue.Pointer
                    && (arg.Storage != nullptr || arg.NullConditionalBorrowStorage != nullptr)
                    && !(arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()))
                {
                    llvm::Value* address = LowerPointerParamArg(arg);
                    if (!candParamItr->IsAlias && !candParamItr->IsCxxRefToPointer
                        && !candParamItr->CxxConstRef() && !candParamItr->IsRvalueRef
                        && IsCxxRecord(candParamItr->TypeName)
                        && IsCxxRecord(arg.TypeAndValue.TypeName))
                    {
                        TypeAndValue sourcePointer = arg.TypeAndValue;
                        sourcePointer.Pointer = true;
                        address = AdjustCxxPointerForStore(
                            *candParamItr, sourcePointer, address,
                            std::format("parameter '{}' of '{}'", candParamItr->VariableName,
                                        diagnosticFunctionName));
                    }
                    argList.push_back(address);
                }
                else if (!arg.TypeAndValue.Pointer && arg.Storage == nullptr
                         && arg.Primary != nullptr && arg.Primary->getType()->isStructTy())
                {
                    argList.push_back(LowerPointerParamArg(arg));
                }
                else
                {
                    argList.push_back(LowerPointerParamArg(arg));
                }

                // A `move` parameter is checked while the argument's origin is still visible.
                llvm::Value* loweredArg = argList.back();
                if (candParamItr->IsMove && RejectMoveParamFromNonHeapAddress(
                        diagnosticFunctionName, candParamItr->VariableName, loweredArg))
                    return nullptr;
                }
            }
            else if (!inVariadicRange && candParamItr->IsFunctionPointer
                     && !ParameterIsAliasByPointer(*candParamItr))
            {
                // function<T> parameter - dispatch depends on whether the callee is extern C.
                llvm::Value* val = arg.Primary ? arg.Primary : LoadArgStorage(arg);
                // Inspect the actual LLVM param type to distinguish fat struct vs C fn ptr.
                unsigned llvmParamIndex = (unsigned)argList.size();
                if (!candidate.External)
                {
                    llvmParamIndex = 0;
                    for (size_t i = 0; i < argIndex && i < candidate.Parameters.size(); i++)
                        llvmParamIndex += ParameterCarriesRawArrayCount(candidate.Parameters[i]) ? 2u : 1u;
                }
                // A C++ class return's hidden sret pointer is an LLVM param that argList never holds:
                // skip it, or a Lambda<> param reads the sret slot as its own.
                if (candidate.Recipe.retSlot.kind == AbiSlot::SRetReturn)
                    llvmParamIndex += 1;
                auto* llvmParamTy = candidate.Function->getFunctionType()->getParamType(llvmParamIndex);
                // A bare overloaded name needs the destination signature before either the
                // internal closure ABI or the external thin-pointer ABI lowers it.
                if (!arg.CallerName.empty() && llvm::isa<llvm::Function>(val))
                {
                    auto overloads = functionTable.find(ResolveQualifiedName(arg.CallerName));
                    if (overloads != functionTable.end() && overloads->second.size() > 1)
                    {
                        if (NamedFunctionOverloadForFuncPtr(arg.CallerName, *candParamItr) == nullptr)
                            LogErrorMessage("no overload of '{}' matches function type '{}'",
                                { arg.CallerName, FuncPtrSpellingOf(*candParamItr) });
                        int expectedCount = (int)candParamItr->FuncPtrParams.size();
                        if (auto* correctFn = GetFunctionForFuncPtr(arg.CallerName, expectedCount,
                                &candParamItr->FuncPtrParams, &*candParamItr,
                                /*compareReturnOwnership*/ true))
                            val = correctFn;
                    }
                }
                // Check the selected overload: arg.Primary can still be the wrong first
                // overload and may have an alias ABI the destination overload does not.
                // A named function must bind to the callback's complete ABI even when its
                // expression already carries function-pointer type metadata.
                if (auto* fnVal = llvm::dyn_cast_or_null<llvm::Function>(val);
                    fnVal != nullptr)
                {
                    if (const FunctionSymbol* fnSym = FindSymbolForFunction(fnVal))
                    {
                        const std::string bindingName = arg.CallerName.empty()
                            ? fnSym->UniqueName : arg.CallerName;
                        if (RejectFuncPtrBind(bindingName, *fnSym, &*candParamItr,
                                              &*candParamItr))
                            return nullptr;
                        const TypeAndValue actualSig = FuncPtrSigOfSymbol(*fnSym);
                        std::string bindMismatch = DescribeFuncPtrBindMismatch(
                            bindingName, actualSig, *candParamItr,
                            /*compareReturnOwnership*/ true);
                        if (!bindMismatch.empty()) LogError(bindMismatch);
                        // A single overload can bypass GetFunctionForFuncPtr's overload ranking.
                        // Keep the declarator's move-flag predicate on both thin and fat callbacks.
                        if (!HasFunctionWithMoveFlags(bindingName, candParamItr->FuncPtrParams))
                            LogErrorMessage(
                                "function '{}' has no overload matching the '{}' modifiers required by parameter '{}' - '{}' is part of the function-pointer type",
                                { bindingName, "move", candParamItr->VariableName, "move" });
                    }
                }
                // T287: a lambda literal or a function-pointer variable must agree with the slot's 'move'
                // parameters and owning return, as a bare named function does above (named args skip here).
                if (!(!arg.CallerName.empty() && llvm::isa_and_nonnull<llvm::Function>(val))
                    && ArgumentIsFunctionPointerish(arg))
                {
                    if (std::string why = FuncPtrValueOwnershipReason(arg.TypeAndValue, *candParamItr);
                        !why.empty())
                        LogErrorMessage("cannot pass this function-pointer value to parameter '{}': {}",
                            { candParamItr->VariableName, why });
                }
                if (llvmParamTy->isStructTy())
                {
                    // Internal function<T>: provide a closure fat struct {i8*, i8*}.
                    if (val && ClosureValueCanAdaptToSlot(arg, *candParamItr))
                        val = AdaptClosureValueToSlot(val, arg, *candParamItr);
                    else if (val && !val->getType()->isStructTy())
                    {
                        // Re-resolve a NAMED FUNCTION only: skips same-key method overloads and
                        // picks matching 'move' flags. On a call result CallerName is the CALLEE.
                        if (!arg.CallerName.empty() && llvm::isa<llvm::Function>(val))
                        {
                            int expectedCount = (int)candParamItr->FuncPtrParams.size();
                            auto overloads = functionTable.find(ResolveQualifiedName(arg.CallerName));
                            if (overloads != functionTable.end() && overloads->second.size() > 1)
                            {
                                if (auto* correctFn = GetFunctionForFuncPtr(arg.CallerName, expectedCount,
                                        &candParamItr->FuncPtrParams, &*candParamItr,
                                        /*compareReturnOwnership*/ true))
                                    val = correctFn;
                            }
                            else if (auto* correctFn = GetFunctionForFuncPtr(arg.CallerName, expectedCount,
                                         &candParamItr->FuncPtrParams, &*candParamItr,
                                         /*compareReturnOwnership*/ true))
                                val = correctFn;
                        }
                        // Same provenance gate virtual dispatch applies (LowerByValueArg): under
                        // opaque pointers a data pointer would otherwise land in the code slot.
                        val = WidenToClosureFatChecked(val, arg, candParamItr->VariableName);
                    }
                }
                else
                {
                    // Extern C-compatible parameter: provide a bare C function pointer.
                    // The CFlat function's raw address escapes into separately-linked C code
                    // that may store and later call it by pointer, so restore external linkage
                    // (CreateFunctionDefinition defaults non-extern functions to internal) to
                    // keep the symbol's identity across the lld-link boundary.
                    bool madeCxxCallback = false;
                    if (auto* escFn = llvm::dyn_cast<llvm::Function>(val))
                    {
                        if (escFn->getLinkage() == llvm::Function::InternalLinkage)
                            escFn->setLinkage(llvm::Function::ExternalLinkage);
                        // Every call through a function pointer uses the C ABI of its signature, so
                        // C and C++ callees both get the thin value (C-ABI thunk when lowered).
                        val = MakeThinFnPtrValue(escFn, *candParamItr);
                        madeCxxCallback = true;
                    }
                    if (val && val->getType()->isStructTy())
                    {
                        // The argument is a CFlat closure fat struct {code, env} - a lambda or a
                        // `function<>` variable. A C function pointer is a bare code address with
                        // no env slot; the shared helper passes a provably non-capturing invoker
                        // and rejects anything that would lose captured state across the C ABI.
                        // A rejection does not return, so this never stores null.
                        val = LowerClosureFatToThinFnPtr(val, llvmParamTy,
                            candParamItr->VariableName, arg.LambdaCaptureNames);
                    }
                    else if (candidate.IsCxx && llvmParamTy->isPointerTy()
                             && CxxSpellingHasPointerTarget(
                                 CxxReferenceParameterSpelling(candidate, argIndex))
                             && IsNullPointerConstantArgument(arg, candidate.IsCxx))
                    {
                        if (IsCxxReferenceParameter(candidate, argIndex)
                            && !CxxReferenceAllowsNullPointerConversion(*candParamItr,
                                CxxReferenceParameterSpelling(candidate, argIndex)))
                            LogError("a null pointer constant cannot bind this C++ reference parameter");
                        // Literal 0 matched as a C++ null pointer constant: an integer cannot be
                        // bitcast to ptr (invalid constant cast), so pass the typed null.
                        val = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(llvmParamTy));
                    }
                    else if (val && !val->getType()->isPointerTy())
                    {
                        val = builder->CreateBitCast(val, llvmParamTy, "fn_for_extern");
                    }
                    else if (val && !madeCxxCallback)
                    {
                        // Same provenance gate virtual dispatch applies (LowerByValueArg): the
                        // bitcast below would otherwise make a data pointer callable as code.
                        CheckThinFnPtrArgProvenance(val, arg, candParamItr->VariableName);
                        val = builder->CreateBitCast(val, llvmParamTy, "fn_for_extern");
                    }
                }
                argList.push_back(val);
            }
            else if (!inVariadicRange && ParameterIsAliasByPointer(*candParamItr)
                     && IsRawPointerToCoreUnique(arg, *candParamItr))
            {
                // A raw pointer names no wrapper to borrow, so build one into a temporary and
                // borrow that - the same construction the by-value arm performs.
                llvm::Value* wrapped = CreateCoreUniqueFromRawPointerCall(arg, *candParamItr);
                auto* wrapperTy = GetType(*candParamItr);
                auto* tmp = AllocaAtEntry(wrapperTy, nullptr, "unique.aliasarg");
                builder->CreateStore(wrapped, tmp);
                argList.push_back(tmp);
            }
            else if (!inVariadicRange && ParameterIsAliasByPointer(*candParamItr))
            {
                // The callee may re-initialize any field under the aliased argument path.
                if (const std::string& path = arg.FieldPathText.empty() ? arg.CallerName : arg.FieldPathText;
                    !path.empty())
                    RecordNullEvent(nulldf::EventKind::ClearFields, path, 0, 0);
                argList.push_back(LowerAliasByPointerArg(arg, *candParamItr));
            }
            else
            {
                llvm::Value* value = nullptr;
                const bool aliasSlotParam = !inVariadicRange && !candidate.IsCxx
                    && ParamIsAliasReturnSlot(candidate.ReturnType, *candParamItr);
                if (arg.Primary == nullptr)
                {
                    value = LoadArgStorage(arg);
                }
                else
                {
                    value = arg.Primary;
                }
                // A generic-substituted thin function<> parameter keeps only its encoded name. A
                // named function bound to it needs the same C-ABI entry a spelled function<> gets.
                if (!inVariadicRange && !candParamItr->Pointer && llvm::isa_and_nonnull<llvm::Function>(value))
                {
                    const std::string encodedName = ResolveTypeAlias(candParamItr->TypeName);
                    if (const TypeAndValue* thinSig = IsThinEncodedClosureType(encodedName)
                            ? GetEncodedClosureType(encodedName) : nullptr)
                    {
                        if (!arg.CallerName.empty())
                            if (auto* correctFn = GetFunctionForFuncPtr(arg.CallerName,
                                    (int)thinSig->FuncPtrParams.size(), &thinSig->FuncPtrParams, thinSig,
                                    /*compareReturnOwnership*/ true))
                                value = correctFn;
                        value = MakeThinFnPtrValue(value, *thinSig);
                    }
                }

                if (!inVariadicRange)
                {
                    if (ConvertTupleArgument(arg, *candParamItr))
                        value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                    if (IsRawPointerToCoreUnique(arg, *candParamItr))
                        value = CreateCoreUniqueFromRawPointerCall(arg, *candParamItr);
                    else
                    {
                        // Canonical by-value arg lowering (string coercion + move heap-copy);
                        // shared with virtual dispatch via CallInterfaceMethod.
                        value = LowerByValueArg(value, *candParamItr, arg);
                    }
                    // A `const T&` scalar converts to its referent first (ConvertCxxOperatorFloatOperand).
                    if (candidate.IsCxx && value != nullptr)
                        value = ConvertCxxOperatorFloatOperand(value, arg, *candParamItr);

                    // An owning-struct RVALUE temp passed to a by-value BORROW param has no named
                    // owner and the callee will not free it; register it for end-of-full-expression
                    // destruction. A param that TAKES ownership is excluded (it frees the temp): a
                    // `move` param, or an inferred owning-value move-SINK - otherwise the sink slot
                    // AND this end-of-expr flush both free the temp -> double-free.
                    // A CONSUME-inferred sink of a copyable owner does NOT take ownership (its store
                    // is a copy), so an rvalue temp must still be registered for end-of-expr freeing.
                    const bool externByValueReturnParam = candidate.ReturnsAliasOfByValueParam
                        && !candidate.ReturnsAlias
                        && candParamItr->IsReturnInferredSink && !candParamItr->IsWriteInferredSink
                        && !candParamItr->Pointer
                        && !candParamItr->IsAlias && !candParamItr->IsMove
                        && ResolveTypeAlias(candParamItr->TypeName)
                            == ResolveTypeAlias(candidate.ReturnType.TypeName);
                    bool aliasReturnConsumes = (aliasSlotParam || externByValueReturnParam)
                        && !IsCopyableType(candParamItr->TypeName);
                    bool paramTakesOwnership = candParamItr->IsMove || aliasReturnConsumes
                        || (!candParamItr->Pointer && IsCoreUniqueType(candParamItr->TypeName))
                        || (OwningSinkConsumesConcrete(*candParamItr)
                            && (candParamItr->TypeName == "string" || IsOwningValueType(candParamItr->TypeName)));
                    if (aliasSlotParam)
                    {
                        const bool phiArg = arg.Primary != nullptr && llvm::isa<llvm::PHINode>(arg.Primary);
                        std::vector<llvm::Value*> aliasAncestors;
                        std::vector<std::pair<llvm::Value*, llvm::Value*>> aliasAncestorOwners;
                        // i1 slot, false from function entry, so a join or loop path that skips this
                        // call never reads it unset; set here to whether `cond` held on this run.
                        auto fromFlag = [this](llvm::Value* cond) {
                            auto* flag = AllocaAtEntry(builder->getInt1Ty(), nullptr, "aliasslot.from");
                            llvm::IRBuilder<> eb(flag->getParent(), std::next(flag->getIterator()));
                            eb.CreateStore(builder->getInt1(false), flag);
                            builder->CreateStore(cond, flag);
                            return flag;
                        };
                        if (arg.Primary != nullptr)
                            for (const auto& aliasTemp : aliasReturnTempSlots_)
                            {
                                auto* loaded = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
                                const bool carriesAliasResult = aliasTemp.Result == arg.Primary
                                    || (loaded != nullptr
                                        && loaded->getPointerOperand() == aliasTemp.Result);
                                if (carriesAliasResult)
                                {
                                    aliasAncestors.push_back(aliasTemp.Slot);
                                    for (auto* ancestor : aliasTemp.AncestorSlots)
                                        if (std::find(aliasAncestors.begin(), aliasAncestors.end(), ancestor)
                                            == aliasAncestors.end())
                                            aliasAncestors.push_back(ancestor);
                                    // Only a temp can hand ownership down the chain: the inner result
                                    // selected that temp's slot, or a slot that itself carried it.
                                    auto* innerSelected = builder->CreateICmpEQ(aliasTemp.Result, aliasTemp.Slot,
                                                                                "aliasslot.inner.selected");
                                    if (std::any_of(pendingOwnedStructTemps.begin(), pendingOwnedStructTemps.end(),
                                            [&](const PendingOwnedStructTemp& p) { return p.Alloca == aliasTemp.Slot; }))
                                        aliasAncestorOwners.emplace_back(aliasTemp.Slot, fromFlag(innerSelected));
                                    for (const auto& [ancestor, flag] : aliasTemp.AncestorOwners)
                                        aliasAncestorOwners.emplace_back(ancestor, fromFlag(builder->CreateAnd(
                                            innerSelected, builder->CreateLoad(builder->getInt1Ty(), flag))));
                                }
                            }
                        bool temp = BorrowedOwningStructTempQualifies(
                            arg, phiArg && !arg.TernaryTempAlreadyRegistered);
                        // `f(c ? mk(1) : mk(2))`: each arm registered its own temp; the joined value
                        // moves into the slot, so the slot takes those entries over.
                        if (!temp && phiArg && arg.TernaryTempAlreadyRegistered)
                            temp = AdoptTernaryArmStructTemps(llvm::cast<llvm::PHINode>(arg.Primary));
                        // A source the ledger already owns (a direct sret argument, registered by the
                        // parser for unwind cover) stays the one owner: the borrowed copy does not register.
                        if (temp && arg.Primary != nullptr)
                            if (auto* produced = llvm::dyn_cast<llvm::LoadInst>(arg.Primary);
                                produced != nullptr && IsLoweredCFlatOnlyStruct(arg.TypeAndValue.TypeName)
                                && HasForeignNontrivialCxxField(arg.TypeAndValue.TypeName)
                                && std::any_of(pendingOwnedStructTemps.begin(),
                                    pendingOwnedStructTemps.end(),
                                    [&](const PendingOwnedStructTemp& e) {
                                        return e.Alloca == produced->getPointerOperand();
                                    }))
                                temp = false;
                        for (auto* root : AliasOriginRootsOfArgument(arg))
                            if (std::find(aliasOriginRoots.begin(), aliasOriginRoots.end(), root)
                                == aliasOriginRoots.end())
                                aliasOriginRoots.push_back(root);
                        auto* slot = AllocaAtEntry(value->getType(), nullptr, "aliasslot");
                        builder->CreateStore(value, slot);
                        aliasSlots.push_back({ slot, candParamItr->TypeName, temp,
                                               std::move(aliasAncestors), std::move(aliasAncestorOwners) });
                        value = slot;
                    }
                    else if (!paramTakesOwnership)
                        RegisterBorrowedByValueArgTemp(arg, *candParamItr);
                }
                else if (value->getType()->isIntegerTy(1))
                {
                    // C default argument promotion for a variadic slot: 'bool' (i1) widens to
                    // int and is ALWAYS zero-extended (true -> 1, never -1). Without this the
                    // vararg slot keeps the caller's garbage upper bits.
                    value = Upconvert(value, builder->getInt32Ty(), true);
                }
                else if (value->getType()->isIntegerTy(8) || value->getType()->isIntegerTy(16))
                {
                    // C default argument promotion for a variadic slot: widen a sub-int
                    // integer to int, choosing zero- vs sign-extension by the source type's
                    // signedness so that e.g. u8 255 promotes to 255, not -1. Signedness is
                    // only known here (CreateFunctionCall sees a bare llvm::Value).
                    value = PromoteToInt(value, arg.TypeAndValue.IsUnsignedInteger() != -1);
                }
                else if (!arg.TypeAndValue.Pointer
                         && value->getType() == llvm::StructType::getTypeByName(*context, "string"))
                {
                    // Keyed on the REPRESENTATION, not the spelling: an interpolated string
                    // literal reaches here as a string struct with no 'string' TypeName.
                    // A 'string' is a {ptr,len} value type, not a char*. A variadic slot is
                    // untyped, so the compiler cannot know the callee wants the char* (the
                    // format string is not visible here) - passing the struct silently feeds
                    // the LENGTH to the next slot and crashes on a second '%s'. cflat already
                    // rejects string -> char* at a typed parameter; be consistent and make the
                    // user state the lowering.
                    LogErrorMessage(
                        "cannot pass '{}' to the variadic '{}' of '{}': a variadic slot is "
                        "untyped and a '{}' is a {} value, not a '{}' - the length "
                        "field would be read as the next argument. Pass the buffer explicitly with "
                        "'{}' (e.g. {}).", { "string", "...", diagnosticFunctionName, "string", "{ptr,len}",
                                              "char*", ".data()", "printf(\"%s\", s.data())" });
                }

                argList.push_back(value);
            }
            if (!inVariadicRange && candParamItr != candidate.Parameters.end() - 1)
                ++candParamItr;
            argIndex++;
        }

        // A C++ parameter mapped as a plain pointer (a function-typed parameter of a function pointer)
        // takes a bare code address, never the closure pair; lowering rejects a capturing closure.
        if (candidate.IsCxx)
            for (size_t i = 0; i < argList.size() && i < candidate.Parameters.size(); ++i)
            {
                auto* fatType = llvm::dyn_cast<llvm::StructType>(argList[i]->getType());
                if (fatType == nullptr || !fatType->hasName() || fatType->getName() != "__closure_fat_ptr"
                    || !candidate.Parameters[i].Pointer)
                    continue;
                argList[i] = LowerClosureFatToThinFnPtr(argList[i], builder->getPtrTy(),
                    candidate.Parameters[i].VariableName, matched[i].LambdaCaptureNames);
            }
        // Intercept __atomic_* stubs: emit LLVM atomic IR directly.
        if (candidate.Function->getName().starts_with("__atomic_")
            || candidate.Function->getName().starts_with("_Interlocked"))
        {
            auto* atomicResult = TryEmitAtomicBuiltin(candidate.Function->getName().str(), argList);
            if (atomicResult != nullptr)
            {
                lastCallReturnType = candidate.ReturnType;
                lastCallReturnsOwned = false;
                lastCallReturnsAllocAlign = 0;
                return atomicResult;
            }
        }


        // Check: bonded value must not be passed to a move parameter (would transfer ownership out of scope).
        auto bondedDestinationWithinSources = [&](size_t sourceIndex) {
            if (candidate.Function == nullptr || sourceIndex >= candidate.Parameters.size()
                || !matched[sourceIndex].FieldName.empty())
                return false;
            auto sourceLLVM = CFlatParameterLLVMIndex(candidate, (unsigned)sourceIndex);
            if (!sourceLLVM.has_value()) return false;
            bool nonParameterSink = false;
            const auto sinks = FunctionArgumentStoreSinks(candidate.Function, *sourceLLVM,
                                                          nonParameterSink);
            if (sinks.empty() || nonParameterSink) return false;
            bool foundSink = false;
            for (unsigned sinkLLVM : sinks)
            {
                size_t sinkIndex = candidate.Parameters.size();
                for (size_t j = 0; j < candidate.Parameters.size(); ++j)
                    if (auto paramLLVM = CFlatParameterLLVMIndex(candidate, (unsigned)j);
                        paramLLVM.has_value() && *paramLLVM == sinkLLVM)
                    {
                        sinkIndex = j;
                        break;
                    }
                if (sinkIndex == candidate.Parameters.size()) return false;
                const NamedVariable* destination = nullptr;
                if (candidate.IsMethod && sinkIndex == 0 && callReceiver.has_value())
                    destination = &*callReceiver;
                else if (sinkIndex < matched.size())
                    destination = &matched[sinkIndex];
                if (destination == nullptr || destination->CallerName.empty()
                    || !destination->FieldName.empty())
                    return false;
                const NamedVariable* destinationLocal = nullptr;
                for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
                    if (auto it = frame.namedVariable.find(destination->CallerName);
                        it != frame.namedVariable.end())
                    {
                        destinationLocal = &it->second;
                        break;
                    }
                if (destinationLocal == nullptr || destinationLocal->TypeAndValue.Pointer
                    || destinationLocal->TypeAndValue.ElemPointer
                    || IsFunctionParameter(destination->CallerName)) return false;
                const size_t destinationDepth = FindVariableScopeDepth(destination->CallerName);
                if (destinationDepth == SIZE_MAX) return false;
                for (const auto& source : matched[sourceIndex].BondedSources)
                {
                    const size_t sourceDepth = FindVariableScopeDepth(source);
                    if (sourceDepth == SIZE_MAX || destinationDepth < sourceDepth)
                        return false;
                    // Same scope: locals die in reverse declaration order, so the destination
                    // must be declared after the source.
                    if (destinationDepth == sourceDepth)
                    {
                        const NamedVariable sourceLocal = GetScopedLocalOrArgument(source);
                        if (sourceLocal.DeclSequence == 0 || destinationLocal->DeclSequence == 0
                            || destinationLocal->DeclSequence <= sourceLocal.DeclSequence)
                            return false;
                    }
                }
                foundSink = true;
            }
            return foundSink;
        };

        for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); i++)
        {
            bool isCoreUniqueConstructor = i == 0 && IsCoreUniqueType(functionName);
            bool isCoreUniqueReset = candidate.IsMethod && functionName == "reset" && i > 0
                && !candidate.Parameters.empty() && IsCoreUniqueType(candidate.Parameters[0].TypeName);
            if (candidate.Parameters[i].IsMove && candidate.Parameters[i].Pointer
                && (isCoreUniqueConstructor || isCoreUniqueReset))
            {
                const auto& arg = matched[i];
                bool isNull = arg.Primary != nullptr
                    && llvm::isa<llvm::ConstantPointerNull>(arg.Primary);
                bool owningLocalCopyWasRebound = false;
                if (arg.BorrowsOwningLocal && arg.OwningLocalStorage != nullptr)
                {
                    auto* owner = FindVariableByStorage(arg.OwningLocalStorage);
                    owningLocalCopyWasRebound = arg.PointerRebound
                        || (owner != nullptr && owner->PointerRebound);
                }
                bool isBorrowed = arg.IsBorrowed || arg.IsAliasBorrow
                    || arg.TypeAndValue.IsAlias || arg.BorrowsOwnedElement
                    || (arg.BorrowsOwningLocal && !owningLocalCopyWasRebound);
                bool isOwned = !isBorrowed && (arg.IsOwning || arg.IsOwningString
                    || arg.IsOwningStruct || arg.TypeAndValue.IsMove
                    || IsOwningPtrTempValue(arg.Primary)
                    || IsMovedOutPtrValue(arg.Primary)
                    || owningLocalCopyWasRebound
                    || (arg.FieldName.empty() && !arg.CallerName.empty()
                        && IsVariableOwning(arg.CallerName)));
                // Temporary blessing until the deferred general move-sink borrow rule lands.
                bool tempUniqueFieldSource = JoinCarriesOwningTempUniqueField(arg.Primary)
                    || (arg.FromOwningTempField && arg.OwningTempParent);
                if ((isCoreUniqueConstructor || isCoreUniqueReset) && !isNull && isOwned
                    && !tempUniqueFieldSource && arg.TypeAndValue.Pointer)
                {
                    std::string uniqueType = isCoreUniqueConstructor
                        ? SpellType(*this, TypeAndValue{ .TypeName = functionName })
                        : [&] {
                            TypeAndValue base = candidate.Parameters[0];
                            base.Pointer = false;
                            base.ElemPointer = false;
                            base.PointerDepth = 0;
                            base.IsArrayView = false;
                            return SpellType(*this, base);
                        }();
                    std::string destinationName;
                    if (isCoreUniqueReset && !matched.empty())
                        destinationName = matched[0].CallerName.empty()
                            ? matched[0].TypeAndValue.VariableName : matched[0].CallerName;
                    RecordUniqueOwnerLoopSink(arg, uniqueType, destinationName,
                        isCoreUniqueReset);
                }
                if (!isNull && !isOwned && !tempUniqueFieldSource)
                {
                    const std::string sourceName = BorrowedSourceDiagnosticName(arg);
                    std::string uniqueType = isCoreUniqueConstructor
                        ? SpellType(*this, TypeAndValue{ .TypeName = functionName })
                        : [&] {
                            TypeAndValue base = candidate.Parameters[0];
                            base.Pointer = false;
                            base.ElemPointer = false;
                            base.PointerDepth = 0;
                            base.IsArrayView = false;
                            return SpellType(*this, base);
                        }();
                    std::string destinationName;
                    if (isCoreUniqueReset && !matched.empty())
                        destinationName = matched[0].CallerName.empty()
                            ? matched[0].TypeAndValue.VariableName : matched[0].CallerName;
                    if (sourceName.empty() && destinationName.empty())
                        LogErrorMessage(
                            "cannot {} {} from a borrowed value - the source still owns it; use 'new', "
                            "a 'move' expression, or a move-returning call",
                            { isCoreUniqueReset ? "reset" : "initialize", uniqueType });
                    else if (sourceName.empty())
                        LogErrorMessage(
                            "cannot {} {} '{}' from a borrowed value - the source still owns it; use 'new', "
                            "a 'move' expression, or a move-returning call",
                            { isCoreUniqueReset ? "reset" : "initialize", uniqueType, destinationName });
                    else if (destinationName.empty())
                        LogErrorMessage(
                            "cannot {} {} from borrowed value '{}' - the source still owns it; use 'new', "
                            "a 'move' expression, or a move-returning call",
                            { isCoreUniqueReset ? "reset" : "initialize", uniqueType, sourceName });
                    else
                        LogErrorMessage(
                            "cannot {} {} '{}' from borrowed value '{}' - the source still owns it; use 'new', "
                            "a 'move' expression, or a move-returning call",
                            { isCoreUniqueReset ? "reset" : "initialize", uniqueType, destinationName,
                              sourceName });
                }
            }

            /*
             * The general SLOT-MOVE rule. Binding a BORROWED PARAMETER of the enclosing function
             * (or a local that copied one) to a `move` sink parameter hands the callee a pointer
             * the caller still owns and will free again at its own scope exit - a double free,
             * whether the `move` is spelled or implicit. Moving out of the owning SLOT reached
             * THROUGH the borrow (`move parent->children[i]`, `move _root`) stays legal and is the
             * recommended fix: the slot is the one owner and the move nulls it. Storage must be a
             * direct alloca, so every field / element access is exempt by construction. Unknown
             * provenance ACCEPTS.
             */
            if (!isCoreUniqueConstructor && !isCoreUniqueReset)
            {
                const auto& sinkParam = candidate.Parameters[i];
                if (!candidate.IsCxx && !sinkParam.Pointer
                    && ResolveTypeAlias(sinkParam.TypeName) == "string"
                    && IsNullptrLiteralExpressionTree(matched[i].SourceExpressionContext))
                {
                    if (matched[i].SourceExpressionContext != nullptr
                        && matched[i].SourceExpressionContext->getStart() != nullptr)
                        SetSourceLocation(
                            matched[i].SourceExpressionContext->getStart()->getLine(),
                            matched[i].SourceExpressionContext->getStart()->getCharPositionInLine());
                    const std::string targetName = sinkParam.VariableName.empty()
                        ? "parameter" : sinkParam.VariableName;
                    LogError(std::format("cannot initialize string '{}' from nullptr", targetName));
                }
                bool foreignCxxPointerSink = candidate.IsCxx && matched[i].IsExplicitMove
                    && sinkParam.Pointer
                    && !sinkParam.IsAlias && !sinkParam.IsRvalueRef
                    && !sinkParam.IsCxxRefToPointer && !sinkParam.CxxConstRef();
                bool paramIsSink = !sinkParam.IsAlias
                    && ((sinkParam.IsMove
                         && (sinkParam.Pointer || sinkParam.IsInterfacePointer
                             || sinkParam.IsFatInterfaceValue()))
                        // A `unique<T>` BY-VALUE parameter is a sink without the keyword: the
                        // type says the callee takes ownership.
                        || (!sinkParam.Pointer && IsCoreUniqueType(sinkParam.TypeName))
                        || foreignCxxPointerSink);
                // The implicit receiver is stored as '<Type>__'; diagnostics name it 'this'.
                const bool implicitThis = candidate.IsMethod && i == 0
                    && sinkParam.VariableName == sinkParam.TypeName + "__";
                const std::string sinkParamName = implicitThis ? "this" : sinkParam.VariableName;
                // Ruling 2026-10-31: an address-of binding is a proven borrow for a CFlat move sink.
                // C++ callees keep their accepted pointer semantics (test_cpp_interop T248 leg).
                if (paramIsSink && !candidate.IsCxx && matched[i].IsExplicitMove
                    && MoveSourceIsAddressBorrow(matched[i]))
                    LogBorrowedMoveSlotError();
                if (paramIsSink)
                    DiagnoseBorrowedMoveSinkArg(diagnosticFunctionName,
                        sinkParamName, matched[i]);
                if (!sinkParam.ViewFieldMovePaths.empty())
                    DiagnoseBorrowedViewFieldMoveArg(diagnosticFunctionName,
                        sinkParamName, matched[i], sinkParam.ViewFieldMovePaths,
                        candidate.IsMethod && i == 0);
            }

            // [immovable]: a by-value or `move` parameter takes the value itself, so passing any
            // value of an immovable type transfers it (a temporary is copied in too). Pointer/alias borrow.
            {
                const auto& p = candidate.Parameters[i];
                const auto& a = matched[i];
                const bool byValueSink = !p.Pointer && !p.ElemPointer && !p.IsAlias && !p.IsArrayView
                    && !p.IsInterface && !p.IsFunctionPointer;
                if (byValueSink && !a.TypeAndValue.Pointer && (a.IsExplicitMove || !IsImmovableFreshOperand(a))
                    && IsImmovableType(a.TypeAndValue.TypeName))
                    LogErrorMessage("parameter '{}': cannot pass a value of type '{}' to a by-value or 'move' "
                        "parameter of '{}' - the type is [immovable], so its value may not be transferred",
                        { p.VariableName, SpellDiagnosticType(*this, a.TypeAndValue), SpellFunctionSymbol(*this, diagnosticFunctionName) });
            }
            if (candidate.Parameters[i].IsMove && matched[i].IsBonded
                && !bondedDestinationWithinSources(i))
                LogErrorMessage("parameter '{}': cannot pass bonded value to '{}' parameter - bonded values cannot be transferred out of their source's scope",
                    { candidate.Parameters[i].VariableName, "move" });
            if (candidate.Function != nullptr && matched[i].IsBonded
                && !matched[i].BondedSources.empty())
            {
                const auto sourceLLVM = CFlatParameterLLVMIndex(candidate, (unsigned)i);
                const bool stores = sourceLLVM.has_value()
                    && FunctionArgumentDefinitelyStoresOutsideCall(candidate.Function,
                                                                   *sourceLLVM, true);
                const bool hasNamedStoreDestination = sourceLLVM.has_value()
                    && !FunctionArgumentStoreDestinations(candidate.Function,
                                                          *sourceLLVM).empty();
                bool coreListMethod = false;
                if (candidate.IsMethod && !candidate.Parameters.empty()
                    && candidate.Parameters.front().Pointer)
                {
                    std::string_view base = MangledBase(candidate.Parameters.front().TypeName);
                    if (size_t dot = base.rfind('.'); dot != std::string_view::npos)
                        base.remove_prefix(dot + 1);
                    coreListMethod = base == "list"
                        && gts.coreGenericTemplates.count(
                            std::string(MangledBase(candidate.Parameters.front().TypeName))) != 0;
                }
                if (stores && (matched[i].CallerName.empty() || candidate.IsMethod
                        || hasNamedStoreDestination) && !coreListMethod
                    && !bondedDestinationWithinSources(i))
                    LogErrorMessage(
                        "bonded value cannot be stored in a struct field or through a pointer - bond lifetime would be untrackable",
                        {});
            }
            if ((OwningSinkConsumesConcrete(candidate.Parameters[i])
                    || (candidate.Parameters[i].IsConsumeInferredSink
                    && !candidate.Parameters[i].IsReturnInferredSink
                    && !candidate.Parameters[i].IsWriteInferredSink))
                && matched[i].IsBonded && !bondedDestinationWithinSources(i))
                LogErrorMessage("parameter '{}': cannot pass bonded value to '{}' parameter - bonded values cannot be transferred out of their source's scope",
                    { candidate.Parameters[i].VariableName, "consuming" });
            // A core unique<T> wrapper owns one T, never a raw new T[n] allocation. The source
            // provenance is visible here before move transfer; unknown sources fail open.
            const auto& arg = matched[i];
            const auto& adoptedParam = candidate.Parameters[i];
            if (candidate.External && candidate.HasCFlatBody
                && ParameterCarriesRawArrayCount(adoptedParam)
                && HasRawNewArrayProvenance(arg))
            {
                const std::string sourceName = arg.CallerName.empty()
                    ? (arg.TypeAndValue.VariableName.empty() ? std::string("<expression>")
                                                              : arg.TypeAndValue.VariableName)
                    : arg.CallerName;
                LogError(std::format(
                    "cannot pass owning heap array '{}' to parameter '{}' of '{}': the extern C ABI "
                    "does not carry the array element count",
                    sourceName, adoptedParam.VariableName, diagnosticFunctionName));
            }
            const bool coreUniqueReceiver = candidate.IsMethod
                && !candidate.Parameters.empty()
                && IsCoreUniqueType(candidate.Parameters.front().TypeName);
            const bool directUniqueAdoption =
                (i == 0 && IsCoreUniqueType(functionName))
                || (coreUniqueReceiver && i > 0);
            if (adoptedParam.IsMove && adoptedParam.Pointer
                && !adoptedParam.ElemPointer && !adoptedParam.IsArrayView)
            {
                RecordUniqueAdoptionForward(arg, candidate.Function,
                    static_cast<unsigned>(i), directUniqueAdoption);
                if (directUniqueAdoption || adoptedParam.IsUniqueAdoptedParam)
                    MarkCurrentMoveParamUniqueAdopted(arg);
                if (HasRawNewArrayProvenance(arg)
                    && (arg.SourceExpressionContext != nullptr || receiverCallSite != nullptr))
                    RecordUniqueAdoptionArrayCall(candidate.Function,
                        static_cast<unsigned>(i), arg, adoptedParam.VariableName,
                        diagnosticFunctionName, directUniqueAdoption,
                        receiverCallSite != nullptr
                            ? static_cast<antlr4::ParserRuleContext*>(
                                const_cast<void*>(receiverCallSite))
                            : nullptr);
            }
            if (!candidate.Parameters[i].Pointer
                && IsCoreUniqueType(candidate.Parameters[i].TypeName)
                && HasRawNewArrayProvenance(arg))
            {
                const std::string sourceName = arg.CallerName.empty()
                    ? (arg.TypeAndValue.VariableName.empty() ? std::string("<expression>")
                                                              : arg.TypeAndValue.VariableName)
                    : arg.CallerName;
                const auto* source = arg.CallerName.empty()
                    ? FindLiveNamedVariable(arg.TypeAndValue.VariableName)
                    : FindLiveNamedVariable(arg.CallerName);
                const bool isKnownRawArray = arg.IsNewAllocated
                    || (source != nullptr && source->IsNewAllocated);
                LogErrorMessage(
                    isKnownRawArray
                        ? "cannot pass owning heap array '{}' to parameter '{}' of '{}': "
                          "unique<T> does not own arrays"
                        : "cannot pass owning pointer '{}' to parameter '{}' of '{}': hold the "
                          "result in a 'unique T*' local",
                    { sourceName, candidate.Parameters[i].VariableName, diagnosticFunctionName });
            }
            // The element slot of a borrowing container is a legal `move` destination: the
            // container keeps the ONLY handle afterwards (manual-free idiom), so the generic
            // "move into a borrow parameter transfers nothing" diagnostic is wrong there.
            const bool cxxXvalueBindsConstRef = candidate.IsCxx
                && candidate.Parameters[i].CxxConstRef()
                && matched[i].IsNormalizedCxxXvalue;
            if (!cxxXvalueBindsConstRef
                && !IsBorrowingContainerElementSink(functionName, candidate.Parameters, i,
                                                    candidate.IsMethod))
                DiagnoseExplicitMoveToBorrowParam(functionName, candidate.Parameters[i], matched[i],
                                                   candidate.IsCxx);
            RejectOwningLocalIntoBorrowingContainer(functionName, candidate.Parameters, i,
                                                    candidate.IsMethod, matched[i]);
            RejectOwningLocalIntoBorrowingHelper(functionName, candidate, i, matched[i]);
            // A string LITERAL is a 'const char*', never a 'T*' - the ARGUMENT leg of the same
            // gate the declarator, `=`, brace-init, field-default and return sites apply.
            const TypeAndValue& parameter = candidate.Parameters[i];
            const bool cppClassReference = candidate.IsCxx && parameter.IsCxxRef()
                && IsCxxRecord(parameter.TypeName);
            if (IsStringLiteralIntoStructPointer(parameter, matched[i].Primary))
            {
                if (cppClassReference)
                {
                    const CxxArgConversion conversion = ClassifyCxxImplicitArgument(
                        matched[i], parameter, /*cxxByValueParam*/ false);
                    if (conversion == CxxArgConversion::Convertible)
                        continue; // A viable reference conversion was materialized above.
                    if (conversion == CxxArgConversion::NonConstLvalueRef
                        || conversion == CxxArgConversion::ExplicitCtor)
                    {
                        const std::string block = DescribeCxxImplicitArgumentBlock(
                            matched[i], parameter, /*cxxByValueParam*/ false);
                        if (!block.empty())
                            LogError(std::format("argument {} of '{}': {}", i,
                                                 diagnosticFunctionName, block));
                    }
                }
                LogError(DescribeStringLiteralIntoStructPointer(
                    parameter,
                    std::format("parameter '{}' of '{}'",
                                candidate.Parameters[i].VariableName, diagnosticFunctionName)));
            }
        }

        // C-extern ABI lowering: when the resolved candidate has struct-by-value params or
        // return, the LLVM Function was declared with the lowered signature (iN coerce /
        // byval ptr / sret). The current argList still holds CFlat-natural struct values -
        // EmitAbiLoweredCall rewrites it to match the recipe and reloads the struct return
        // for the caller. Otherwise fall through to the existing call path.
        // Remember where this callee was first called, so an end-of-module diagnostic
        // (CheckPoisonedFunctionCalls) can point at the real call site.
        // Refuse before any argument is committed: a potentially throwing C++ callee has no
        // landing pad on the CFlat side.
        RejectThrowingCxxFunction(candidate, diagnosticFunctionName);
        if (candidate.IsCxx && candidate.Function != nullptr)
            ValidateCxxDemand(candidate.Function->getName().str());

        if (candidate.Function != nullptr)
            firstCallLocation_.emplace(candidate.Function->getName().str(), FirstCallSite{
                currentLine, currentColumn, firstCallLocation_.size()});
        // A caller in an eagerly instantiated generic body is live only when it is reached itself.
        if (candidate.Function != nullptr && gts.activeInstantiationOrigin.valid
            && builder->GetInsertBlock() != nullptr && builder->GetInsertBlock()->getParent() != nullptr
            && (gts.genericStructTemplates.count(gts.activeInstantiationOrigin.templateName) != 0
                || gts.genericClassTemplates.count(gts.activeInstantiationOrigin.templateName) != 0))
            genericBodyFunctions_.insert(builder->GetInsertBlock()->getParent());

        // The pointer arm holds for a CFlat callee too: overload scoring accepts a derived C++
        // pointer for any public-base parameter, so the argument must arrive adjusted either way.
        if (!candidate.IsCxx && !candidate.Recipe.hasLowering)
            for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size()
                            && i < argList.size(); ++i)
            {
                // A `D[2]` argument converts as the `D*` it decays to.
                const TypeAndValue at = CxxArrayArgumentPointer(matched[i], argList[i]);
                const TypeAndValue& pt = candidate.Parameters[i];
                if ((IsCxxDerivedToBasePointer(at, pt) && !at.ElemPointer)
                    || IsCxxDerivedToClangBasePointer(at, pt))
                    argList[i] = LowerCxxPointerToBase(at.TypeName, pt.TypeName, false, argList[i],
                                                       SpellType(*this, at), SpellType(*this, pt),
                                                       "the argument");
                else if (uint64_t off = 0; IsCxxDerivedToBasePointer(at, pt)
                         && [&] { bool inaccessible = false;
                                  return FindCxxBaseOffset(at.TypeName, pt.TypeName, off,
                                                           inaccessible); }())
                    argList[i] = EmitCxxBaseAdjust(argList[i], off);
            }
        llvm::Value* rawReturnCountSlot = nullptr;
        if (!candidate.Recipe.hasLowering && !candidate.External)
        {
            std::vector<llvm::Value*> abiArgs;
            abiArgs.reserve(argList.size() + candidate.Parameters.size() + 1);
            size_t normalIndex = 0;
            for (size_t i = 0; i < candidate.Parameters.size() && normalIndex < argList.size(); i++)
            {
                abiArgs.push_back(argList[normalIndex++]);
                if (ParameterCarriesRawArrayCount(candidate.Parameters[i]))
                    abiArgs.push_back(RawArrayCountArgument(matched[i]));
            }
            while (normalIndex < argList.size()) abiArgs.push_back(argList[normalIndex++]);
            if (ReturnCarriesRawArrayCount(candidate.ReturnType))
            {
                rawReturnCountSlot = CreateRawArrayReturnCountSlot();
                abiArgs.push_back(rawReturnCountSlot);
            }
            argList = std::move(abiArgs);
        }

        std::vector<llvm::Value*> cflatRawArrayCounts;
        if (!candidate.External && candidate.Recipe.hasLowering)
        {
            cflatRawArrayCounts.resize(candidate.Parameters.size(), nullptr);
            for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); ++i)
                if (ParameterCarriesRawArrayCount(candidate.Parameters[i]))
                    cflatRawArrayCounts[i] = RawArrayCountArgument(matched[i]);
        }

        // Null move sources before the callee can observe or reseat an aliased slot.
        moveTransferConsumedTemps_.clear();
        /*
         * A generated C++ wrapper or constructor thunk: clang's SELECTED callee decides how each
         * function-pointer argument binds (CSigEntry::paramBindKinds). By value ('v') nulls the
         * source before the call. A by-value slot the callee reads ('V') gets its own temp copy,
         * so the source is nulled before the call too and a callee reseat of it survives. A
         * reference ('r'/'R') or an unknown binding forwards the source untouched, as C++ does.
         */
        std::vector<LLVMBackend::NamedVariable> slotBefore;
        const bool slotWrapper = candidate.IsCxx && candidate.UniqueName.starts_with("__cflat_");
        if (slotWrapper)
        {
            // A thunk registers under its own name; a wrapper under the call name, keyed by linkage.
            std::string bindKinds;
            for (const std::string& key : { candidate.UniqueName, functionName })
                if (auto sigs = cxxFunctionSignatures_.find(key);
                    bindKinds.empty() && sigs != cxxFunctionSignatures_.end())
                    for (auto sig = sigs->second.rbegin(); sig != sigs->second.rend(); ++sig)
                        if (sig->linkageName == candidate.UniqueName || key == candidate.UniqueName)
                        {
                            bindKinds = sig->paramBindKinds;
                            break;
                        }
            // T518: a trivially copyable early snapshot is the argument only for a by-value selection.
            // (A non-trivially-copyable early copy is decided by SwitchCxxDirectByValueCall; unset
            // here, it stays unconstructed.)
            for (size_t i = 0; i < matched.size(); ++i)
                if (llvm::StoreInst* decision = matched[i].CxxEarlyCopyDecision;
                    decision != nullptr && matched[i].CxxEarlyCopySlot == nullptr)
                    decision->setOperand(0, builder->getInt1(i < bindKinds.size() && bindKinds[i] == 'v'));
            slotBefore = matched;
            for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
            {
                if (!candidate.Parameters[i].IsFunctionPointer) continue;
                const char kind = i < bindKinds.size() ? bindKinds[i] : '.';
                if (kind == 'v') continue;
                const bool copySlot = kind == 'V' && matched[i].IsExplicitMove
                    && i < argList.size() && matched[i].Primary != nullptr
                    && argList[i] == matched[i].Primary && argList[i]->getType()->isPointerTy();
                if (copySlot)
                {
                    llvm::Value* temp = AllocaAtEntry(builder->getPtrTy(), nullptr, "cxx.fptr.moved");
                    builder->CreateStore(builder->CreateLoad(builder->getPtrTy(), argList[i]), temp);
                    argList[i] = temp;
                    continue;
                }
                slotBefore[i].IsCxxReferenceSink = true;
            }
        }
        std::vector<TypeAndValue> transferParamsStorage;
        const std::vector<TypeAndValue>* transferParams = &candidate.Parameters;
        if (candidate.IsCxx && candidate.IsMethod
            && candidate.CxxRefQualifier == cflat_cinterop::CxxRefQualifierRValue
            && !candidate.Parameters.empty())
        {
            // The implicit object parameter is pointer-shaped, but a &&-qualified member binds
            // it as an rvalue reference for move tracking just like an explicit T&& parameter.
            transferParamsStorage = candidate.Parameters;
            transferParamsStorage.front().IsRvalueRef = true;
            transferParams = &transferParamsStorage;
        }
        TypeAndValue deferredBraceCallSignature;
        if (pendingCxxBraceCallCaptureSite_ != nullptr
            && receiverCallSite == pendingCxxBraceCallCaptureSite_
            && !pendingCxxBraceCallCaptureType_.empty()
            && CxxBraceCallCaptureSignature(candidate, argList.size(),
                pendingCxxBraceCallCaptureType_, deferredBraceCallSignature, &matched))
        {
            TypeAndValue signature = std::move(deferredBraceCallSignature);
            const bool cflatMethodThis = candidate.IsMethod && !candidate.IsCxx
                && !candidate.Parameters.empty();
            DeferredCxxBraceCall deferred;
            llvm::AllocaInst* callableSlot = AllocaAtEntry(
                builder->getPtrTy(), nullptr, "cxx.brace.callable");
            builder->CreateStore(candidate.Function, callableSlot);
            deferred.Callable.Primary = builder->CreateLoad(
                builder->getPtrTy(), callableSlot, "cxx.brace.callable.value");
            deferred.Callable.BaseType = candidate.Function->getType();
            deferred.Callable.TypeAndValue = signature;
            deferred.Callable.TypeAndValue.VariableName.clear();
            deferred.Callable.CallerName.clear();
            deferred.Callable.IsRvalue = true;
            deferred.ReturnType = candidate.ReturnType;
            deferred.CallSite = receiverCallSite;
            deferred.Arguments.reserve(argList.size());
            for (size_t i = 0; i < argList.size(); ++i)
            {
                NamedVariable argument;
                argument.TypeAndValue = candidate.Parameters[i];
                argument.TypeAndValue.VariableName.clear();
                if (cflatMethodThis && i == 0)
                {
                    argument.TypeAndValue.TypeName = "void";
                    argument.TypeAndValue.Pointer = true;
                    argument.TypeAndValue.PointerDepth = 1;
                    argument.TypeAndValue.ElemPointer = false;
                    argument.TypeAndValue.IsAlias = false;
                    argument.TypeAndValue.IsRvalueRef = false;
                }
                // A scalar capture's lvalue reference argument is already its referent's address.
                if (IsCxxBraceScalarCallType(pendingCxxBraceCallCaptureType_) && candidate.IsCxx
                    && !argument.TypeAndValue.IsRvalueRef
                    && (argument.TypeAndValue.IsAlias || argument.TypeAndValue.IsCxxRef()))
                {
                    argument.TypeAndValue = CxxBraceReferencePointerType(argument.TypeAndValue);
                }
                argument.Primary = argList[i];
                // A function-pointer argument crosses as the value the direct call passes (a
                // non-capturing lambda's code address included), not as a named designator.
                if (argument.TypeAndValue.IsFunctionPointer && argList[i] != nullptr
                    && argList[i]->getType()->isPointerTy())
                {
                    llvm::AllocaInst* slot = AllocaAtEntry(builder->getPtrTy(), nullptr, "cxx.brace.fnptr");
                    builder->CreateStore(argList[i], slot);
                    argument.Primary = builder->CreateLoad(builder->getPtrTy(), slot, "cxx.brace.fnptr.value");
                }
                else if (!(cflatMethodThis && i == 0) && CxxBraceCallClassLvalueParameter(candidate, i, &matched))
                {
                    // The wrapper copies or binds `*p`, as clang does for the lvalue argument.
                    argument.TypeAndValue = TypeAndValue{ .TypeName = ResolveTypeAlias(
                        candidate.Parameters[i].TypeName), .Pointer = true, .PointerDepth = 1 };
                    argument.Primary = matched[i].Storage;
                    // A reference parameter is spelled as its referent pointer: no dereference.
                    const TypeAndValue& parameter = candidate.Parameters[i];
                    deferred.Dereferenced.resize(argList.size(), false);
                    deferred.Dereferenced[i] = !parameter.IsAlias && !parameter.IsCxxRef();
                }
                else if (!(cflatMethodThis && i == 0) && CxxBraceCallClassTempParameter(candidate, i, &matched))
                {
                    if (IsCxxBraceWrapperBuiltCall(matched[i]))
                    {
                        // Spelled as the address of the wrapper's own temporary (see the @F1 spelling).
                        argument = matched[i];
                        argument.TypeAndValue.VariableName.clear();
                        deferred.Arguments.push_back(std::move(argument));
                        continue;
                    }
                    const AbiSlot& slot = candidate.Recipe.paramSlots[i];
                    llvm::Value* temp = matched[i].Storage;
                    if (!IsOwnedCxxPrvalueArgument(matched[i], slot.structTy))
                    {
                        // A class lvalue: copied here, where the eager call copies it; caller-destroyed.
                        const std::string type = ResolveTypeAlias(candidate.Parameters[i].TypeName);
                        temp = AllocaAtEntry(slot.structTy, nullptr, "cxx.brace.argcopy", slot.align);
                        if (!EmitCxxByValueParamConstruct(type, temp, matched[i].Storage, false,
                                "into a by-value parameter", CxxConstReceiverKind(matched[i]) != 0))
                            return nullptr;
                        RegisterOwnedCxxParamTempAt(temp, type, pendingOwnedStructTemps.size());
                    }
                    argument.TypeAndValue.Pointer = true;
                    argument.TypeAndValue.PointerDepth = 1;
                    argument.TypeAndValue.IsOwningSink = false;
                    argument.TypeAndValue.IsConsumeInferredSink = false;
                    argument.TypeAndValue.IsReturnInferredSink = false;
                    argument.TypeAndValue.IsWriteInferredSink = false;
                    argument.Primary = temp;
                }
                argument.BaseType = argument.Primary != nullptr ? argument.Primary->getType() : nullptr;
                argument.IsRvalue = true;
                deferred.Arguments.push_back(std::move(argument));
            }
            cxxBraceCallCaptures_.push_back(std::move(deferred));
            lastCallReturnType = candidate.ReturnType;
            lastCallReturnValueCv_ = CxxReturnValueCv(candidate);
            return llvm::UndefValue::get(GetType(candidate.ReturnType));
        }
        // A class call left for the brace wrapper is only valid in a captured call: refuse, never
        // lower it as a value.
        for (const auto& argument : matched)
            if (IsCxxBraceWrapperBuiltCall(argument))
            {
                LogError(std::format("C++ free function '{}' has a direct class construction "
                                     "argument that cannot be forwarded", diagnosticFunctionName));
                return nullptr;
            }
        ApplyMoveParamTransfer(functionName, *transferParams, slotWrapper ? slotBefore : matched,
                               true, candidate.IsMethod, true, candidate.IsCxx);
        if (!candidate.IsCxx)
            NullAliasedUniqueByValueArgs(*transferParams, matched, argList);
        std::vector<llvm::Value*> sinkConsumedTemps = std::move(moveTransferConsumedTemps_);
        moveTransferConsumedTemps_.clear();
        // An lvalue into a by-value trivially copyable C++ class parameter is a copy-init: clang
        // still requires a usable copy constructor (the nontrivial path checks it below).
        for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); ++i)
        {
            const TypeAndValue& param = candidate.Parameters[i];
            const NamedVariable& arg = matched[i];
            if (param.Pointer || param.IsAlias || param.IsRvalueRef || param.IsCxxRef()
                || arg.TypeAndValue.Pointer
                || ((arg.IsRvalue || arg.Storage == nullptr) && !arg.IsExplicitMove)
                || ResolveTypeAlias(arg.TypeAndValue.TypeName) != ResolveTypeAlias(param.TypeName)
                || cxxInPlaceConvertedSlots_.count(arg.Storage) != 0
                || cxxInPlaceConvertedSlots_.count(arg.CxxEarlyCopySlot) != 0)
                continue;
            // `f(move x)` / a consumed last use move-constructs the parameter.
            if (arg.IsExplicitMove || arg.CxxParamLastUse || arg.UncopyableStructLastUse)
            {
                const std::string why = CxxCopyInitRefusal(param.TypeName, false, true,
                    CxxCopyInitSite::Parameter, param.VariableName, diagnosticFunctionName);
                if (!why.empty()) LogError(why);
                continue;
            }
            const CxxCopyCtorFault fault = CxxTrivialCopyCtorRefusal(param.TypeName,
                CxxConstReceiverKind(arg) != 0, false);
            // An explicit copy ctor, or a CFlat struct whose member-wise copy is deleted.
            if (fault == CxxCopyCtorFault::None || fault == CxxCopyCtorFault::CopyExplicit)
            {
                const std::string why = CxxCopyInitRefusal(param.TypeName, CxxConstReceiverKind(arg) != 0,
                    false, CxxCopyInitSite::Parameter, param.VariableName, diagnosticFunctionName);
                if (!why.empty()) LogError(why);
                continue;
            }
            const bool moveRemedy = CxxTrivialCopyCtorRefusal(param.TypeName, false, true)
                == CxxCopyCtorFault::None;
            const std::string shown = DisplayCxxClassName(param.TypeName);
            const bool deleted = fault == CxxCopyCtorFault::CopyDeleted;
            if (deleted && moveRemedy)
                LogErrorMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                                     "constructor is deleted - pass 'move x' or a temporary",
                    { shown, param.VariableName, diagnosticFunctionName });
            else if (deleted)
                LogErrorMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                                     "constructor is deleted",
                    { shown, param.VariableName, diagnosticFunctionName });
            else if (moveRemedy)
                LogErrorMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                                     "constructor is not accessible - pass 'move x' or a temporary",
                    { shown, param.VariableName, diagnosticFunctionName });
            else
                LogErrorMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its copy "
                                     "constructor is not accessible",
                    { shown, param.VariableName, diagnosticFunctionName });
        }

        /*
         * M4b - foreign nontrivial C++ values crossing this call by value.
         *
         * Argument: clang arranges it Indirect-WITHOUT-byval, i.e. a bare pointer to storage the
         * CALLER owns. So copy-construct (or move-construct for `move x`) a temp here and hand
         * over its address; the byte copy the generic ByVal path would do is illegal for such a
         * type. Under Itanium the caller destroys that temp after the call, so it joins the
         * ordinary end-of-statement owned-temp list (whose destructor for this class IS the C++
         * complete-object destructor); under the MS ABI the CALLEE destroys its by-value
         * parameter, so the temp is handed over and never destroyed here.
         *
         * Result: an armed declaration slot (pendingCxxSretDest_) becomes the sret pointer, so
         * the callee constructs directly into the local and nothing is copied back out.
         */
        std::vector<llvm::Value*> cxxIndirectArgAddrs;
        llvm::Value* cxxSretDest = nullptr;
        llvm::Value* cxxRetTemp = nullptr;
        // T407: a memberwise copy of a native struct, decided at module end. Not the synth's own
        // field copies (the outer copy site stands for them).
        if (functionName == "copy" && candidate.UniqueName.ends_with(".copy.synth")
            && builder->GetInsertBlock() != nullptr
            && !builder->GetInsertBlock()->getParent()->getName().contains(".copy.synth"))
            NoteThisClosureCopySite(candidate.ReturnType.TypeName, ThisClosureCopyKind::Copy);
        const bool cxxClassReturn = candidate.Recipe.hasLowering
            && candidate.Recipe.retSlot.kind == AbiSlot::SRetReturn
            && !candidate.ReturnType.Pointer
            && ReturnsViaInPlaceSret(candidate.ReturnType.TypeName);
        const bool nativeValueConstructor = candidate.Recipe.hasLowering
            && candidate.Recipe.retSlot.kind == AbiSlot::SRetReturn
            && IsNativeValueConstructor(functionName, candidate.ReturnType,
                                        candidate.Parameters);
        const bool cxxClassParam = std::any_of(candidate.Recipe.paramSlots.begin(),
            candidate.Recipe.paramSlots.end(), [&](const AbiSlot& slot) {
                return slot.kind == AbiSlot::ByVal && slot.structTy != nullptr;
            });
        if (candidate.Recipe.hasLowering && (candidate.IsCxx || cxxClassReturn || cxxClassParam))
        {
            size_t insertedCxxParamTemps = 0;
            // An earlier C++ object already built in its parameter slot is the formal a deferred
            // default names: `move a` / `a.v = 1` act on it, never on the caller's source.
            auto evaluateDeferredDefault = [&](size_t i) {
                std::vector<NamedVariable> boundArgs = matched;
                std::vector<bool> rebound(boundArgs.size(), false);
                for (size_t j = 0; j < i && j < cxxIndirectArgAddrs.size()
                     && j < boundArgs.size(); ++j)
                {
                    if (cxxIndirectArgAddrs[j] == nullptr
                        || candidate.Recipe.paramSlots[j].kind != AbiSlot::ByVal
                        || candidate.Recipe.paramSlots[j].structTy == nullptr
                        || !IsForeignNontrivialCxxClass(candidate.Parameters[j].TypeName))
                        continue;
                    NamedVariable formal;
                    formal.TypeAndValue = candidate.Parameters[j];
                    formal.Storage = cxxIndirectArgAddrs[j];
                    formal.BaseType = candidate.Recipe.paramSlots[j].structTy;
                    formal.Primary = CreateLoad(formal.BaseType, formal.Storage);
                    boundArgs[j] = std::move(formal);
                    rebound[j] = true;
                }
                NamedVariable parsed = cflatDefaultArgumentEvaluator(
                    candidate.UniqueName, i, candidate.Parameters[i], boundArgs);
                for (size_t j = 0; j < boundArgs.size() && j < matched.size(); ++j)
                    if (!rebound[j]) matched[j] = std::move(boundArgs[j]);
                return parsed;
            };
            for (size_t i = 0; i < candidate.Recipe.paramSlots.size()
                            && i < candidate.Parameters.size(); ++i)
            {
                auto deferredScalar = std::find_if(deferredScalarArgs.begin(), deferredScalarArgs.end(),
                    [&](const auto& entry) { return entry.first == i; });
                if (deferredScalar != deferredScalarArgs.end())
                {
                    const auto& param = candidate.Parameters[i];
                    llvm::Value* value = nullptr;
                    bool sourceUnsigned = false;
                    if (matched[i].CxxDefaultInitIndex == -3 && cflatDefaultArgumentEvaluator)
                    {
                        NamedVariable parsed = evaluateDeferredDefault(i);
                        value = parsed.Primary;
                        if (value == nullptr && parsed.Storage != nullptr)
                            value = CreateLoad(GetType(parsed.TypeAndValue), parsed.Storage);
                        sourceUnsigned = parsed.TypeAndValue.IsUnsignedInteger() != -1;
                    }
                    if (value == nullptr)
                        value = CreateOverloadedFunctionCall(matched[i].CallerName, {});
                    llvm::Type* target = argList[deferredScalar->second] != nullptr
                        ? argList[deferredScalar->second]->getType() : nullptr;
                    if (value == nullptr || target == nullptr)
                        LogErrorMessage("cannot evaluate default argument for parameter '{}' of '{}'",
                                        { param.VariableName, diagnosticFunctionName });
                    if (target->isIntegerTy(1) && !value->getType()->isIntegerTy(1))
                        value = CoerceToBoolCondition(value);
                    else if (value->getType() != target)
                        value = ConvertScalarToType(value, target, sourceUnsigned,
                                                    param.IsUnsignedInteger() != -1);
                    matched[i].Primary = value;
                    matched[i].BaseType = value->getType();
                    matched[i].IsRvalue = true;
                    matched[i].CxxDefaultInitIndex = -1;
                    argList[deferredScalar->second] = value;
                    continue;
                }
                if (candidate.Recipe.paramSlots[i].kind != AbiSlot::ByVal) continue;
                const std::string& pn = candidate.Parameters[i].TypeName;
                const bool cxxObject = IsForeignNontrivialCxxClass(pn);
                const bool cflatHolder = !cxxObject && HasForeignNontrivialCxxField(pn);
                if (!cxxObject && !cflatHolder) continue;
                if (cxxObject && i < matched.size()
                    && matched[i].CxxDefaultInitIndex == -3)
                {
                    NamedVariable parsed;
                    if (cflatDefaultArgumentEvaluator) parsed = evaluateDeferredDefault(i);
                    if (parsed.Primary == nullptr && parsed.Storage == nullptr)
                    {
                        llvm::Value* generated =
                            CreateOverloadedFunctionCall(matched[i].CallerName, {});
                        if (generated == nullptr)
                            LogErrorMessage("cannot evaluate default argument for parameter '{}' of '{}'",
                                            { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                        parsed.TypeAndValue = candidate.Parameters[i];
                        parsed.Primary = generated;
                        parsed.BaseType = generated->getType();
                        parsed.IsRvalue = true;
                        if (lastCxxRetValue_ == generated) parsed.Storage = lastCxxRetTemp_;
                        else if (lastLoweredRetValue_ == generated) parsed.Storage = lastLoweredRetTemp_;
                        parsed.IsCxxPrvalueTemp = parsed.Storage != nullptr;
                    }
                    if (!parsed.IsRvalue && !parsed.IsCxxPrvalueTemp)
                    {
                        matched[i] = std::move(parsed);
                    }
                    else
                    {
                        llvm::Value* storage = parsed.Storage;
                        if (storage == nullptr && parsed.Primary == lastCxxRetValue_)
                            storage = lastCxxRetTemp_;
                        if (storage == nullptr && parsed.Primary == lastLoweredRetValue_)
                            storage = lastLoweredRetTemp_;
                        if (storage == nullptr)
                            LogErrorMessage("cannot retain default argument for parameter '{}' of '{}'",
                                            { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                        parsed.Storage = storage;
                        parsed.IsDefaultParamForward = true;
                        parsed.CallerName.clear();
                        matched[i] = std::move(parsed);
                        if (IsCxxParamDestroyedInCallee(pn)) UnregisterOwnedStructTemp(storage);
                        cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                        cxxIndirectArgAddrs[i] = storage;
                        continue;
                    }
                }
                if (cxxObject && i < matched.size()
                    && matched[i].CxxDefaultInitIndex == -2)
                {
                    llvm::Value* generated =
                        CreateOverloadedFunctionCall(matched[i].CallerName, {});
                    if (generated == nullptr)
                        LogErrorMessage("cannot evaluate default argument for parameter '{}' of '{}'",
                                        { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                    llvm::Value* storage = nullptr;
                    if (lastCxxRetValue_ == generated) storage = lastCxxRetTemp_;
                    else if (lastLoweredRetValue_ == generated) storage = lastLoweredRetTemp_;
                    if (storage == nullptr)
                        LogErrorMessage("cannot retain default argument for parameter '{}' of '{}'",
                                        { candidate.Parameters[i].VariableName, diagnosticFunctionName });
                    matched[i].CallerName.clear();
                    matched[i].Primary = generated;
                    matched[i].Storage = storage;
                    matched[i].BaseType = generated->getType();
                    matched[i].IsRvalue = true;
                    matched[i].IsCxxPrvalueTemp = true;
                    if (IsCxxParamDestroyedInCallee(pn)) UnregisterOwnedStructTemp(storage);
                    cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                    cxxIndirectArgAddrs[i] = storage;
                    continue;
                }
                if (cxxObject && i < matched.size() && matched[i].CxxEarlyCopySlot != nullptr)
                {
                    llvm::AllocaInst* slot = matched[i].CxxEarlyCopySlot;
                    if (matched[i].CxxEarlyCopyDecision != nullptr)
                        matched[i].CxxEarlyCopyDecision->setOperand(0, builder->getInt1(true));
                    if (IsCxxParamDestroyedInCallee(pn)) UnregisterOwnedStructTemp(slot);
                    cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                    cxxIndirectArgAddrs[i] = slot;
                    continue;
                }
                if (cxxObject && i < matched.size() && matched[i].CxxDefaultInitIndex >= 0)
                {
                    // An omitted class default: constructed now, after the explicit arguments.
                    auto* initTy = llvm::FunctionType::get(builder->getVoidTy(),
                        { builder->getInt32Ty(), builder->getPtrTy() }, false);
                    const std::string initName = CxxDefaultInitHelperName(candidate.UniqueName);
                    CreateCallOrInvoke(initTy, module->getOrInsertFunction(initName, initTy).getCallee(),
                        { builder->getInt32(matched[i].CxxDefaultInitIndex), matched[i].Storage },
                        /*mayUnwind*/ true);
                    if (!IsCxxParamDestroyedInCallee(pn))
                    {
                        RegisterOwnedCxxParamTempAt(matched[i].Storage, pn, pendingOwnedStructTemps.size());
                        ++insertedCxxParamTemps;
                    }
                    cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                    cxxIndirectArgAddrs[i] = matched[i].Storage;
                    continue;
                }
                // TERNARY2: a lowered lvalue copied at its position (before a later argument ran) is
                // the parameter object itself; the callee owns it from here, like a lowered sret result.
                if (cflatHolder && i < matched.size() && matched[i].CxxEarlyCopySlot != nullptr
                    && matched[i].CxxEarlyCopyDecision == nullptr
                    && matched[i].CxxEarlyCopySlot->getAllocatedType() == candidate.Recipe.paramSlots[i].structTy)
                {
                    UnregisterOwnedStructTemp(matched[i].CxxEarlyCopySlot);
                    cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                    cxxIndirectArgAddrs[i] = matched[i].CxxEarlyCopySlot;
                    continue;
                }
                if (cflatHolder && IsLoweredCFlatOnlyStruct(pn) && i < matched.size())
                {
                    auto* resultSlot = LoweredSretTempOf(matched[i].Primary,
                                                         candidate.Recipe.paramSlots[i].structTy);
                    if (resultSlot != nullptr)
                    {
                        const bool explicitMove = matched[i].IsExplicitMove
                            || matched[i].TypeAndValue.IsMove;
                        // Only `move <call>` written as the argument: a `?:` join keeps its own temp (T249).
                        if (explicitMove && matched[i].IsDirectMoveCall)
                        {
                            auto* movedArg = AllocaAtEntry(candidate.Recipe.paramSlots[i].structTy,
                                nullptr, "lowered.move.arg",
                                candidate.Recipe.paramSlots[i].align);
                            UnwindPartialScope movedArgCleanup(*this);
                            NoteUnwindPartial(UnwindPartialEntry::Kind::Members,
                                              resultSlot, pn);
                            if (!EmitLoweredMemberwiseMove(pn,
                                    candidate.Recipe.paramSlots[i].structTy, movedArg,
                                    resultSlot, "into a by-value parameter"))
                                continue;
                            NoteUnwindPartial(UnwindPartialEntry::Kind::Slot, movedArg, pn);
                            if (!matched[i].IsMovedArmCallResultJoin)
                                if (auto* shell = GetOrCreateMovedFromShellDestructor(pn))
                                    builder->CreateCall(shell->getFunctionType(), shell, { resultSlot });
                            cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                            cxxIndirectArgAddrs[i] = movedArg;
                            UnregisterOwnedStructTemp(resultSlot);
                            if (matched[i].Primary == lastLoweredRetValue_)
                            {
                                lastLoweredRetTemp_ = nullptr;
                                lastLoweredRetValue_ = nullptr;
                            }
                            continue;
                        }
                        // A CFlat sret result is already the storage for this by-value parameter.
                        // C++17 prvalue elision binds it directly; the callee owns its lifetime.
                        cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                        cxxIndirectArgAddrs[i] = resultSlot;
                        // The callee now owns the slot: disarm any argument-join owner (no-op otherwise).
                        UnregisterOwnedStructTemp(resultSlot);
                        if (matched[i].Primary == lastLoweredRetValue_)
                        {
                            lastLoweredRetTemp_ = nullptr;
                            lastLoweredRetValue_ = nullptr;
                        }
                        continue;
                    }
                }
                // `take(c ? a : b)` of a lowered struct: both arms are loads of addressable
                // objects, so copy from a join of their addresses, not a relocated value.
                if (cflatHolder && i < matched.size() && matched[i].Storage == nullptr)
                    if (auto* phi = llvm::dyn_cast_or_null<llvm::PHINode>(matched[i].Primary);
                        phi != nullptr && phi->getType() == candidate.Recipe.paramSlots[i].structTy)
                    {
                        bool allLoads = phi->getNumIncomingValues() > 0;
                        for (unsigned k = 0; k < phi->getNumIncomingValues() && allLoads; ++k)
                        {
                            auto* load = llvm::dyn_cast<llvm::LoadInst>(phi->getIncomingValue(k));
                            allLoads = load != nullptr && !IsProducedTempValue(load);
                        }
                        if (allLoads)
                        {
                            llvm::IRBuilder<> joinBuilder(phi->getParent(),
                                phi->getParent()->getFirstInsertionPt());
                            auto* addressJoin = joinBuilder.CreatePHI(builder->getPtrTy(),
                                phi->getNumIncomingValues(), "lowered.arg.addr");
                            for (unsigned k = 0; k < phi->getNumIncomingValues(); ++k)
                                addressJoin->addIncoming(llvm::cast<llvm::LoadInst>(
                                    phi->getIncomingValue(k))->getPointerOperand(),
                                    phi->getIncomingBlock(k));
                            matched[i].Storage = addressJoin;
                        }
                    }
                if (i >= matched.size() || matched[i].Storage == nullptr)
                {
                    if (cflatHolder)
                        LogError(std::format(
                            "cannot pass struct '{}' by value to parameter '{}' of '{}': the "
                            "argument must be a variable, a field or another addressable object "
                            "so the copy constructors of its C++ fields can run", pn,
                            candidate.Parameters[i].VariableName, diagnosticFunctionName));
                    else
                        LogError(std::format(
                            "cannot pass C++ class '{}' by value to parameter '{}' of '{}': the "
                            "argument must be a variable, a field or another addressable object so "
                            "its copy constructor can run", DisplayCxxClassName(pn),
                            candidate.Parameters[i].VariableName, diagnosticFunctionName));
                    continue;
                }
                auto* structTy = candidate.Recipe.paramSlots[i].structTy;
                const bool calleeDestroysCxxParam = IsCxxParamDestroyedInCallee(pn);
                // A C++ class prvalue (call, operator or constructor result) already sits in an owned
                // temp of this full expression. C++17 elision binds that object as the parameter:
                // no second object and no move, as clang does.
                const bool forwardedDefaultParam = matched[i].IsDefaultParamForward
                    && matched[i].Storage != nullptr && matched[i].Storage->getType()->isPointerTy()
                    && !matched[i].TypeAndValue.Pointer && !matched[i].TypeAndValue.IsAlias
                    && !matched[i].TypeAndValue.IsRvalueRef
                    && ResolveTypeAlias(matched[i].TypeAndValue.TypeName)
                        == ResolveTypeAlias(candidate.Parameters[i].TypeName);
                if (cxxObject && (IsOwnedCxxPrvalueArgument(matched[i], structTy)
                    || forwardedDefaultParam))
                {
                    // A callee-destroyed parameter takes the temp's destruction from the caller.
                    if (calleeDestroysCxxParam)
                    {
                        if (auto* storageJoin = llvm::dyn_cast_or_null<llvm::PHINode>(
                                matched[i].Storage))
                            for (unsigned arm = 0; arm < storageJoin->getNumIncomingValues(); ++arm)
                                UnregisterOwnedStructTemp(storageJoin->getIncomingValue(arm));
                        else
                            UnregisterOwnedStructTemp(matched[i].Storage);
                    }
                    cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                    cxxIndirectArgAddrs[i] = matched[i].Storage;
                    continue;
                }
                auto* temp = AllocaAtEntry(structTy, nullptr, "cxx.argtemp",
                                           candidate.Recipe.paramSlots[i].align);
                const bool useMove = candidate.Parameters[i].IsMove
                    || matched[i].IsExplicitMove
                    || matched[i].CxxParamLastUse
                    || (!candidate.IsCxx
                        && IsForeignNontrivialCxxClass(candidate.Parameters[i].TypeName)
                        && candidate.Parameters[i].IsOwningSink
                        && OwningSinkConsumesConcrete(candidate.Parameters[i]))
                    || (matched[i].IsRvalue
                        && (cxxObject || !candidate.IsCxx));
                // A by-value parameter a 'move x' can fill: name the deleted copy and that remedy.
                if (!useMove && cxxObject && FindCxxCopyCtor(pn) == nullptr
                    && IsCopyDeletedCxxLvalue(matched[i])
                    && (FindCxxMoveCtor(pn) != nullptr || TryBindCxxGeneratedMoveCtor(pn) != nullptr))
                {
                    LogError(CxxDeletedCopyMessage(matched[i], candidate.Parameters[i].VariableName,
                                                   diagnosticFunctionName, /*moveRemedy*/ true));
                    continue;
                }
                // `move x` into a by-value C++ class parameter is std::move(x) (ruling 2026-10-01).
                const bool moveConstSource = matched[i].IsExplicitMove
                    && CxxConstReceiverKind(matched[i]) != 0;
                if (matched[i].IsExplicitMove && matched[i].TypeAndValue.TypeName == pn
                    && IsForeignNontrivialCxxClass(pn)
                    && CxxExplicitMoveNeedsTransfer(pn, moveConstSource, false))
                {
                    std::string refusal;
                    const std::string sourceName = matched[i].CallerName.empty()
                        ? matched[i].TypeAndValue.VariableName : matched[i].CallerName;
                    if (!EmitCxxExplicitMoveTransfer(pn, temp, matched[i].Storage,
                            moveConstSource, false, sourceName, refusal))
                    {
                        LogError(refusal);
                        continue;
                    }
                }
                else if (!EmitCxxByValueParamConstruct(pn, temp, matched[i].Storage, useMove,
                                                       "into a by-value parameter",
                                                       CxxConstReceiverKind(matched[i]) != 0)) continue;
                if (cxxObject && !calleeDestroysCxxParam)
                {
                    size_t index = pendingOwnedStructTemps.size();
                    if (matched[i].HasOwnedStructTempRange)
                        index = matched[i].OwnedStructTempEnd + insertedCxxParamTemps;
                    RegisterOwnedCxxParamTempAt(temp, pn, index);
                    ++insertedCxxParamTemps;
                }
                if (useMove && matched[i].IsRvalue)
                    DestroyMovedCxxArgSourceTemp(matched[i].Storage, temp);
                cxxIndirectArgAddrs.resize(candidate.Recipe.paramSlots.size(), nullptr);
                cxxIndirectArgAddrs[i] = temp;
                if (matched[i].CxxParamLastUse && !cflatHolder && !matched[i].IsElementAccess
                    && matched[i].FieldName.empty())
                {
                    const std::string sourceName = matched[i].CallerName.empty()
                        ? matched[i].TypeAndValue.VariableName : matched[i].CallerName;
                    MarkVariableMoved(sourceName);
                }
            }
            if (cxxClassReturn)
            {
                // A CFlat callee builds its result in the caller's slot like clang. A lambda naming
                // a same-type by-value param borrows it (no capture copy): the result copy stays.
                bool hasUnforwardedSameTypeCxxByValueArg = false;
                if (!candidate.IsCxx && !pendingCxxSretReturn_
                    && candidate.LambdaNamesReturnTypeParam
                    && !candidate.ReturnsDirectByValueParam && !candidate.ReturnsMovedByValueParam)
                    for (size_t i = 0; i < candidate.Parameters.size()
                        && i < matched.size(); ++i)
                    {
                        const auto& param = candidate.Parameters[i];
                        if (!param.Pointer && IsCxxRecord(param.TypeName)
                            && param.TypeName == candidate.ReturnType.TypeName
                            && matched[i].IsRvalue && !matched[i].IsExplicitMove)
                        {
                            hasUnforwardedSameTypeCxxByValueArg = true;
                            break;
                        }
                    }
                if (pendingCxxSretDest_ != nullptr
                    && !hasUnforwardedSameTypeCxxByValueArg
                    && (pendingCxxSretDest_ != pendingCxxSretTargetDest_
                        || pendingCxxSretCallSite_ == receiverCallSite)
                    && candidate.ReturnType.TypeName == pendingCxxSretTypeName_)
                {
                    cxxSretDest = pendingCxxSretDest_;
                    pendingCxxSretDest_ = nullptr;
                    pendingCxxSretTypeName_.clear();
                    if (pendingCxxSretTargetDest_ == cxxSretDest)
                    {
                        pendingCxxSretTargetDest_ = nullptr;
                        pendingCxxSretCallSite_ = nullptr;
                    }
                }
                else
                {
                    // No declaration slot is waiting for this result, so the returned object is a
                    // TEMPORARY. It must still be destroyed: give it a named slot and hand that
                    // slot to the ordinary end-of-statement owned-temp list, whose destructor for
                    // this class is the C++ complete-object destructor.
                    cxxSretDest = AllocaAtEntry(candidate.Recipe.retSlot.structTy, nullptr,
                                                "cxx.rettemp", candidate.Recipe.retSlot.align);
                    cxxRetTemp = cxxSretDest;
                }
            }
        }
        if (nativeValueConstructor)
        {
            if (pendingCxxSretDest_ != nullptr
                && (pendingCxxSretDest_ != pendingCxxSretTargetDest_
                    || pendingCxxSretCallSite_ == receiverCallSite)
                && candidate.ReturnType.TypeName == pendingCxxSretTypeName_)
            {
                cxxSretDest = pendingCxxSretDest_;
                pendingCxxSretDest_ = nullptr;
                pendingCxxSretTypeName_.clear();
                if (pendingCxxSretTargetDest_ == cxxSretDest)
                {
                    pendingCxxSretTargetDest_ = nullptr;
                    pendingCxxSretCallSite_ = nullptr;
                }
            }
            else
            {
                cxxSretDest = AllocaAtEntry(candidate.Recipe.retSlot.structTy, nullptr,
                                            "native.ctor.rettemp", candidate.Recipe.retSlot.align);
                cxxRetTemp = cxxSretDest;
            }
        }

        /*
         * M6 - derived-to-base pointer adjustment, and virtual dispatch.
         *
         * Both are pure pointer arithmetic Clang told us the offsets for. An argument typed as a
         * class that publicly derives from the parameter's class is shifted to that base's
         * subobject; a member INHERITED from a non-primary base has its `this` shifted the same
         * way (the offset was recorded when the base's method was cloned onto this class); and a
         * VIRTUAL member is then reached through the pointer loaded out of the receiver's vptr,
         * indexed by the slot ItaniumVTableContext assigned it.
         */
        for (size_t i = 0; i < matched.size() && i < candidate.Parameters.size(); ++i)
        {
            if (!matched[i].TypeAndValue.IsArrayView || matched[i].Storage == nullptr) continue;
            const auto& param = candidate.Parameters[i];
            const bool borrowedView = !candidate.IsCxx && param.IsArrayView
                && !param.IsMove && !param.IsUnique && !param.IsOwningSink;
            if (!borrowedView)
                DisarmNonLocalViewFieldsForEscape(matched[i].Storage, false);
        }
        bool receiverMayHandOut = false;
        if (candidate.IsMethod && !candidate.IsCxx)
            receiverMayHandOut = ReceiverMayHandOutViewOrPointer(candidate);
        if (candidate.IsMethod && !arguments.empty()
            && (!IsReadOnlyMethod(candidate) || receiverMayHandOut))
        {
            const llvm::Value* receiverStorage = arguments[0].Storage;
            if (receiverStorage == nullptr && !matched.empty())
                receiverStorage = matched[0].Storage;
            if (receiverStorage != nullptr)
                DisarmNonLocalViewFieldsForEscape(receiverStorage, true);
        }

        llvm::Value* cxxVirtualCallee = nullptr;
        if (candidate.IsCxx)
        {
            for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size()
                            && i < argList.size(); ++i)
            {
                const TypeAndValue& pt = candidate.Parameters[i];
                const TypeAndValue at = CxxArrayArgumentPointer(matched[i], argList[i]);
                uint64_t off = 0;
                bool inaccessible = false;
                if ((IsCxxDerivedToBasePointer(at, pt) && !at.ElemPointer)
                    || IsCxxDerivedToClangBasePointer(at, pt))
                {
                    argList[i] = LowerCxxPointerToBase(at.TypeName, pt.TypeName, false, argList[i],
                                                       SpellType(*this, at), SpellType(*this, pt),
                                                       "the argument");
                }
                else if (IsCxxDerivedToBasePointer(at, pt))
                {
                    if (FindCxxBaseOffset(at.TypeName, pt.TypeName, off, inaccessible))
                        argList[i] = EmitCxxBaseAdjust(argList[i], off);
                }
                else if (!at.Pointer && pt.Pointer && !pt.ElemPointer
                         && IsCxxDerivedToBaseReferenceBinding(at, pt, matched[i]))
                {
                    LowerCxxReferenceToBase(at.TypeName, pt.TypeName, matched[i], argList[i]);
                }
                else if (std::string spelledBase; at.Pointer && pt.Pointer && pt.TypeName == "void")
                {
                    // A class pointer bound as `void*` still needs its base subobject.
                    bool bySpelling = false;
                    if (CxxVoidParamClassRelation(candidate, i, pt, at, spelledBase, bySpelling)
                        == CxxSpelledParamRelation::Base)
                    {
                        TypeAndValue spelledParam{ .TypeName = spelledBase };
                        spelledParam.Pointer = true;
                        argList[i] = LowerCxxPointerToBase(
                            at.TypeName, spelledBase, bySpelling, argList[i], SpellType(*this, at),
                            bySpelling ? spelledBase + "*" : SpellType(*this, spelledParam),
                            "the argument");
                    }
                }
            }
            if (candidate.IsMethod && !argList.empty() && !candidate.Parameters.empty())
            {
                const std::string thisKey =
                    CxxThisAdjustKey(candidate.Parameters[0].TypeName, candidate.UniqueName);
                auto adj = cxxThisAdjust_.find(thisKey);
                auto viaVirtual = cxxThisVirtualBase_.find(thisKey);
                // The recorded offset of a virtual base holds only in a complete object of the
                // receiver's class; any other receiver reaches the base through clang.
                if (viaVirtual != cxxThisVirtualBase_.end() && !matched.empty()
                    && !IsCxxCompleteObjectValue(matched[0]))
                {
                    TypeAndValue receiverType{ .TypeName = candidate.Parameters[0].TypeName };
                    receiverType.Pointer = true;
                    TypeAndValue ownerType{ .TypeName = viaVirtual->second.first };
                    ownerType.Pointer = true;
                    argList[0] = EmitCxxBaseAdjust(
                        LowerCxxPointerToBase(receiverType.TypeName, ownerType.TypeName, false,
                                              argList[0], SpellType(*this, receiverType),
                                              SpellType(*this, ownerType), "the member call"),
                        viaVirtual->second.second);
                }
                else if (adj != cxxThisAdjust_.end())
                    argList[0] = EmitCxxBaseAdjust(argList[0], adj->second);
                llvm::Value* adjustedThis = argList[0];
                cxxVirtualCallee = EmitCxxVirtualCallee(candidate, argList[0], &adjustedThis);
                if (cxxVirtualCallee != nullptr) argList[0] = adjustedThis;
            }
        }
        /*
         * A C++ class parameter the callee destroys (MSVC, [[clang::trivial_abi]]) passed in
         * registers or coerced: an owned prvalue's destruction moves to the callee at the call, as
         * the indirect path above does. Nothing that can unwind is emitted between here and the call.
         */
        if (candidate.IsCxx && candidate.Recipe.hasLowering)
            for (size_t i = 0; i < candidate.Recipe.paramSlots.size() && i < candidate.Parameters.size()
                            && i < matched.size(); ++i)
            {
                if (candidate.Recipe.paramSlots[i].kind == AbiSlot::ByVal) continue;
                const TypeAndValue& param = candidate.Parameters[i];
                // A reference parameter (`const X&`, `X&&`) is passed as an address, never handed over.
                if (param.Pointer || param.PointerDepth != 0 || param.IsCxxRef() || param.IsRvalueRef
                    || !IsForeignNontrivialCxxClass(param.TypeName)
                    || !IsCxxParamDestroyedInCallee(param.TypeName))
                    continue;
                llvm::Type* classTy = GetType(TypeAndValue{ .TypeName = param.TypeName });
                if (classTy == nullptr || !IsOwnedCxxPrvalueArgument(matched[i], classTy)) continue;
                if (auto* storageJoin = llvm::dyn_cast_or_null<llvm::PHINode>(matched[i].Storage))
                    for (unsigned arm = 0; arm < storageJoin->getNumIncomingValues(); ++arm)
                        UnregisterOwnedStructTemp(storageJoin->getIncomingValue(arm));
                else
                    UnregisterOwnedStructTemp(matched[i].Storage);
            }
        // T518: a by-value selection called through the selected callee's address (its getter).
        if (cxxVirtualCallee == nullptr && candidate.IsCxx)
            if (auto getter = cxxDirectCalleeGetters_.find(candidate.UniqueName);
                getter != cxxDirectCalleeGetters_.end())
            {
                llvm::FunctionCallee getterFn = module->getOrInsertFunction(
                    getter->second, llvm::FunctionType::get(builder->getPtrTy(), false));
                if (auto symbol = cxxDirectCalleeSymbols_.find(candidate.UniqueName);
                    symbol != cxxDirectCalleeSymbols_.end())
                {
                    // An operator calls its callee's symbol; the getter stays used for the demand pass.
                    llvm::appendToCompilerUsed(*module, { llvm::cast<llvm::GlobalValue>(getterFn.getCallee()) });
                    cxxVirtualCallee = module->getOrInsertFunction(
                        symbol->second, candidate.Function->getFunctionType()).getCallee();
                }
                else
                    cxxVirtualCallee = builder->CreateCall(getterFn, {}, "cxx.direct.callee");
                if (auto adjust = cxxDirectCalleeThisAdjust_.find(candidate.UniqueName);
                    adjust != cxxDirectCalleeThisAdjust_.end() && !argList.empty())
                    argList[0] = EmitCxxBaseAdjust(argList[0], adjust->second);
            }

        const bool calleeMayUnwind = CalleeMayUnwind(candidate);
        // Only this call's own invoke treats the sink arguments as handed over; an unwind out of
        // an argument conversion emitted above still owns and frees them.
        struct ConsumedTempsScope
        {
            LLVMBackend& b;
            ~ConsumedTempsScope() { b.unwindCallConsumedTemps_.clear(); }
        } consumedTempsScope{ *this };
        unwindCallConsumedTemps_ = std::move(sinkConsumedTemps);
        // The call's landing pad frees only temps already on the ledger: register a direct C++
        // callee's gated owning-pointer args first (virtual dispatch has no body to prove).
        const bool cxxTempsRegisteredBeforeCall = candidate.IsCxx && !candidate.Recipe.hasLowering
            && cxxVirtualCallee == nullptr
            && RegisterCxxOwningPtrArgsBeforeCall(candidate.Function, argList, calleeMayUnwind);
        if (!candidate.IsCxx && !candidate.Recipe.hasLowering && cxxVirtualCallee == nullptr)
        {
            if (calleeMayUnwind)
                PreserveRetainedJoinArmTempsBeforeCall(candidate.Function, argList);
            if (calleeMayUnwind
                || (candidate.Function != nullptr && candidate.Function->isDeclaration()))
                RegisterDirectOwningPtrArgsBeforeCall(candidate.Function, argList);
        }
        if (IsVerbose() && functionName.find("operator") != std::string::npos)
        {
            const std::string selectedName = candidate.SourceName.empty()
                ? functionName : candidate.SourceName;
            std::cout << std::format("[verbose] selected operator overload: {} ({})\n",
                                     selectedName, candidate.UniqueName);
        }
        // A non-lowered virtual call reaches the vtable slot directly. A variadic member's scalar
        // tail takes the same default promotions as every other variadic call (T161 r3).
        // A native member string operator uses the same receiver storage as a method call.
        if (allowOperatorAliasReturnStringTemp && operatorReceiverStorage != nullptr
            && !candidate.IsCxx && !candidate.External && candidate.IsMethod
            && candidate.ReturnType.TypeName == "string"
            && !candidate.Parameters.empty() && candidate.Parameters[0].Pointer
            && !arguments.empty()
            && arguments[0].TypeAndValue.TypeName == candidate.Parameters[0].TypeName
            && !argList.empty() && argList[0]->getType() == operatorReceiverStorage->getType())
            argList[0] = operatorReceiverStorage;
        const auto emitVirtualCall = [&]() -> llvm::Value*
        {
            auto* fnTy = candidate.Function->getFunctionType();
            std::vector<llvm::Value*> callArgs = argList;
            if (fnTy->isVarArg())
                for (size_t t = fnTy->getNumParams(); t < callArgs.size(); ++t)
                    callArgs[t] = PromoteVariadicArgument(callArgs[t]);
            return CreateCallOrInvoke(fnTy, cxxVirtualCallee, callArgs, calleeMayUnwind);
        };
        const AbiRecipe* callRecipe = variadicCallRecipe.has_value()
            ? &*variadicCallRecipe : nullptr;
        NoteThisClosureMemberCall(candidate.Function);
        llvm::AllocaInst* cxxClosureResultSlot = nullptr;
        if (candidate.CxxClosureResult == FunctionSymbol::CxxClosureResultKind::Value)
        {
            cxxClosureResultSlot = AllocaAtEntry(GetClosureFatPtrType(), nullptr,
                                                 "cxx.closure.result");
            argList.push_back(cxxClosureResultSlot);
        }
        llvm::Value* result = candidate.Recipe.hasLowering || callRecipe != nullptr
            ? EmitAbiLoweredCall(candidate, argList, cxxSretDest,
                                 cxxIndirectArgAddrs.empty() ? nullptr : &cxxIndirectArgAddrs,
                                 cxxVirtualCallee,
                                 cflatRawArrayCounts.empty() ? nullptr : &cflatRawArrayCounts,
                                 calleeMayUnwind, callRecipe)
            : (cxxVirtualCallee != nullptr
                ? emitVirtualCall()
                : CreateFunctionCall(candidate.Function, argList, calleeMayUnwind,
                                     candidate.HasCFlatDefinition()));
        if (cxxClosureResultSlot != nullptr)
            result = builder->CreateLoad(GetClosureFatPtrType(), cxxClosureResultSlot,
                                         "cxx.closure.result.value");
        RecordOpaqueReturnCall(result, candidate.ReturnType.TypeName, functionName);
        unwindCallConsumedTemps_.clear();
        bool aliasStringTempMayOwn = !candidate.IsCxx && !candidate.External
            && TryAdoptAliasReturnStringTemp(result, candidate.ReturnType,
                candidate.ReturnsOwned, candidate.ReturnsAlias,
                candidate.Parameters, argList, &matched);
        // Settle the copy slots of an alias-return call. When every possible source slot holds a
        // temporary, the result is one of them: it owns that value, and a slot the result does not
        // name is destroyed at the end of the full expression (runtime-compared with several).
        // A named source keeps today's non-owning alias; a mixed call frees its temps as before.
        bool resultIsAlias = candidate.ReturnsAlias && !aliasStringTempMayOwn;
        if (!aliasSlots.empty() && result != nullptr && result->getType()->isPointerTy())
        {
            const bool allTemps = std::all_of(aliasSlots.begin(), aliasSlots.end(),
                [](const AliasSlotArg& s) { return s.Temp; });
            if (allTemps && candidate.ReturnsAliasOfByValueParam)
            {
                auto* owned = builder->CreateLoad(GetType(candidate.ReturnType), result, "aliasret.owned");
                if (aliasSlots.size() > 1)
                    for (const auto& s : aliasSlots)
                    {
                        auto* live = AllocaAtEntry(builder->getInt1Ty(), nullptr, "aliasslot.live");
                        builder->CreateStore(builder->CreateICmpNE(result, s.Slot), live);
                        pendingOwnedStructTemps.push_back(
                            { s.Slot, s.TypeName, builder->GetInsertBlock(), live });
                    }
                PropagateProducedTempValue(result, owned);
                aliasTransferResults_.push_back(owned);
                result = owned;
                resultIsAlias = false;
            }
            else if (candidate.ReturnsAliasOfByValueParam)
            {
                // A mixed named/temp call cannot statically know whether the alias result names
                // a borrowed local or the temporary. Keep each temp in the full-expression
                // ledger, so branch and loop paths destroy only slots created by that call.
                for (const auto& s : aliasSlots)
                {
                    if (s.Temp) RegisterOwnedStructTemp(s.Slot, s.TypeName);
                    RegisterAliasReturnTempSlot(result, s.Slot, s.AncestorSlots, shownFunctionName,
                                                s.AncestorOwners);
                }
                RegisterAliasOriginCall(result, aliasOriginRoots, shownFunctionName);
            }
            else
                for (const auto& s : aliasSlots)
                    if (s.Temp) RegisterOwnedStructTemp(s.Slot, s.TypeName);
        }
        if (cxxRetTemp != nullptr)
        {
            // A classified CFlat struct result keeps CFlat by-value ownership (the loaded value
            // is the owned temporary, as before sret); only C++ class results own the slot.
            // A native ctor result keeps CFlat by-value ownership too (its temp is not owned).
            if (!IsLoweredCFlatOnlyStruct(candidate.ReturnType.TypeName) && !nativeValueConstructor)
                RegisterOwnedStructTemp(cxxRetTemp, candidate.ReturnType.TypeName);
            result = builder->CreateLoad(candidate.Recipe.retSlot.structTy, cxxRetTemp);
            // The loaded value stands for the call result: a produced temporary, exactly like
            // the by-value CallInst it replaces (discard and ownership checks key on that).
            if (IsLoweredCFlatOnlyStruct(candidate.ReturnType.TypeName) || nativeValueConstructor)
                nullConditionalTempResults_.push_back(result);
            if (ThisClosureCopySite site; nativeValueConstructor
                && MakeThisClosureCopySite(candidate.ReturnType.TypeName,
                                           ThisClosureCopyKind::FreshStore, site))
                pendingNativeCtorResults_.emplace_back(result, std::move(site));
        }
        if (candidate.Recipe.hasLowering
            && (candidate.IsCxx || cxxClassReturn || nativeValueConstructor)
            && !candidate.ReturnType.Pointer && result != nullptr && result->getType()->isStructTy())
        {
            // Remembered for a declaration initialized by this call: the temp (sret) or null
            // when the ABI returned the object in registers (trivial for calls, a plain store).
            if (!candidate.IsCxx && (IsLoweredCFlatOnlyStruct(candidate.ReturnType.TypeName)
                                     || nativeValueConstructor))
            {
                lastLoweredRetTemp_ = cxxRetTemp;
                lastLoweredRetValue_ = result;
                lastLoweredInPlaceRetTemp_ = (nativeValueConstructor
                    || (candidate.IsMethod && functionName == "copy"))
                    ? cxxRetTemp : nullptr;
            }
            else
            {
                lastCxxRetTemp_ = cxxRetTemp;
                lastCxxRetValue_ = result;
            }
        }

        RegisterRawArrayCallResult(result, rawReturnCountSlot,
                                   candidate.ReturnType.AllocAlignValue,
                                   candidate.ReturnType.IsArrayView,
                                   candidate.ReturnsOwned);

        // Runs before ApplyMoveParamTransfer, whose UnregisterOwnedPtrTemp still has the
        // last word for a sink parameter.
        DropRetainedJoinArmPtrTemps(result);
        if (!cxxTempsRegisteredBeforeCall)
            RegisterNonEscapingOwningPtrArgs(result, candidate.IsCxx);

        // A bare interface element in the core list aliases the object; the caller's owning
        // handle must be retired so removeAt()+delete remains the one release path. Keep this
        // tied to the core list receiver - a user-defined `add` method is not an ownership API.
        if (functionName == "add" && candidate.IsMethod && candidate.Parameters.size() >= 2
            && candidate.Parameters[0].Pointer
            && MangledBase(candidate.Parameters[0].TypeName) == "list"
            && candidate.Parameters[1].IsFatInterfaceValue())
        {
            for (const auto& arg : matched)
            {
                if (!arg.TypeAndValue.IsFatInterfaceValue()
                    || !arg.OwnsInterfaceBox || arg.CallerName.empty() || !arg.FieldName.empty())
                    continue;
                SetVariableOwning(arg.CallerName, false);
                SetVariableOwnsInterfaceBox(arg.CallerName, false);
            }
        }

        // An `adopt` parameter publishes an owned interface box into callee-managed storage.
        // The source remains readable, but its local teardown ownership is retired.
        for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); i++)
        {
            if (!candidate.Parameters[i].IsAdopt) continue;
            const auto& arg = matched[i];
            bool ownedMoveInterface = arg.TypeAndValue.IsFatInterfaceValue()
                && arg.TypeAndValue.IsMove && arg.Storage == nullptr && arg.FieldName.empty();
            bool ownedInterfaceLocal = arg.OwnsInterfaceBox
                || arg.IsAdoptable
                || (arg.TypeAndValue.IsFatInterfaceValue() && arg.IsOwning && arg.TypeAndValue.IsMove);
            if (arg.TypeAndValue.IsUnique
                || (!ownedInterfaceLocal && !ownedMoveInterface)
                || (!arg.CallerName.empty() && !arg.FieldName.empty()))
                LogErrorMessage(
                    "call to '{}': adopt parameter '{}' requires an owned interface local or "
                    "a move-returning interface result; "
                    "a unique local or borrowed interface cannot be adopted",
                    { diagnosticFunctionName, candidate.Parameters[i].VariableName });
            if (!arg.CallerName.empty())
            {
                SetVariableOwning(arg.CallerName, false);
                SetVariableOwnsInterfaceBox(arg.CallerName, false);
            }
        }

        // A callee that provably hands EXACTLY this owning argument back aliases it, so the
        // result carries the ownership and an owning destination can adopt it.
        AdoptLaunderedOwningTempResult(result);
        // The REJECT-side twin: a callee whose every return reads a live `unique` field hands back
        // an object that field still owns, so this result is a borrow, not something to adopt.
        const auto* uniqueFieldBorrow = !candidate.ReturnsOwned
            ? FindUniqueFieldBorrowReturn(candidate.Function) : nullptr;
        if (result != nullptr && uniqueFieldBorrow != nullptr)
            RegisterUniqueFieldBorrowResult(result, *uniqueFieldBorrow);

        // Extern C function returning a function pointer: the LLVM-level return type is a
        // bare ptr but CFlat function<T> variables hold the {fn, env} closure fat struct.
        // Wrap via a per-signature thunk so the indirect-call path (which always prepends
        // env to the args) reaches the real C function correctly.
        // An alias closure return is the address of the callee's closure slot, not a C pointer.
        if (candidate.ReturnType.IsFunctionPointer
            && !candidate.ReturnType.IsThinFnPtr()
            && !resultIsAlias
            && result != nullptr
            && result->getType()->isPointerTy())
        {
            result = WrapCFuncPtrAsFatStruct(result, candidate.ReturnType);
        }

        // Cache the resolved return type so callers can populate TypeAndValue after the call.
        lastCallReturnType = candidate.ReturnType;
        lastUniqueOwningCallResult = IsUniqueOwningCallResult(candidate.ReturnType) ? result : nullptr;
        lastCallReturnValueCv_ = CxxReturnValueCv(candidate);
        lastCallReturnType.IsAlias = resultIsAlias; // mark borrow-return result; inert until consumed
        if (candidate.IsCxx
            && (candidate.ReturnType.Pointer || candidate.ReturnType.IsAlias
                || IsCxxRecord(candidate.ReturnType.TypeName)))
        {
            for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); ++i)
            {
                const auto& argument = matched[i];
                if (!argument.CxxClosureBorrowed || argument.CxxClosureSignature.empty())
                    continue;
                const std::string& parameter = candidate.Parameters[i].VariableName;
                if (parameter.empty()
                    || candidate.CxxClosureKeptParams.find("," + parameter + ",") == std::string::npos)
                    continue;
                llvm::Value* storage = argument.Storage;
                auto* reference = llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(argument.Primary);
                if (storage == nullptr && reference != nullptr
                    && reference->getMetadata("cflat.cxx.closure.ref") != nullptr)
                    storage = reference->getPointerOperand();
                if (storage == nullptr && !argument.CallerName.empty())
                    if (const auto* source = FindLiveNamedVariable(argument.CallerName))
                        storage = source->Storage;
                if (storage != nullptr)
                    lastCallCxxClosureLenders_.emplace_back(storage,
                        displayName.empty() ? functionNameIn : displayName);
            }
        }
        if (resultIsAlias) RegisterAliasValue(result);
        // The call RESULT is now the current expression value, so a `new`/`move` that ran only in
        // the ARGUMENT list describes a different value: retire its sticky channels here.
        lastOwningResult = false;
        lastAllocAlignment = 0;
        // A unique pointer or core unique return owns like `move`.
        lastCallReturnsOwned = uniqueFieldBorrow == nullptr
            && ((candidate.ReturnsOwned
                    && (!candidate.ReturnType.IsArrayView || candidate.ReturnType.IsMove))
                || aliasStringTempMayOwn
                || (!resultIsAlias && candidate.ReturnType.Pointer
                    && candidate.ReturnType.IsUnique)
                || (!resultIsAlias && !candidate.ReturnType.Pointer
                    && IsCoreUniqueType(candidate.ReturnType.TypeName)));
        // Ledger the owning-return result by value for the no-discard check: string / pointer /
        // interface via lastCallReturnsOwned, plus a by-value owning-value STRUCT return (move S).
        bool ownedValueStructReturn = uniqueFieldBorrow == nullptr && !resultIsAlias
            && !candidate.ReturnType.Pointer
            && candidate.ReturnType.TypeName != "string"
            && IsOwningValueType(candidate.ReturnType.TypeName);
        if (lastCallReturnsOwned || ownedValueStructReturn)
        {
            RegisterOwnedReturnTemp(result, functionName, candidate.ReturnType,
                                    !aliasStringTempMayOwn);
            // An `alias` return hands back a BORROW the callee still owns. Keep the entry VISIBLE
            // to the no-discard check, but never let it answer an ownership question - otherwise a
            // '?:' arm scores it owning and the receiving local destroys the callee's live value.
            if (resultIsAlias) SuppressCallerRelease(result);
        }
        // Return-type `alignas(_, N)`: the callee hands back an N-aligned heap block. Stamp the
        // side-channel so the receiving local frees via __delete_aligned (consumed in ParseDeclaration).
        lastCallReturnsAllocAlign = candidate.ReturnType.AllocAlignValue;

        // Populate lock-check side-channels for call-site RequiredLocks verification.
        lastCallRequiredLocks = candidate.RequiredLocks;
        lastCallParameterNames.clear();
        for (const auto& p : candidate.Parameters)
            lastCallParameterNames.push_back(p.VariableName);

        // Populate bond side-channel: collect source variable names for bond parameters.
        lastCallIsBonded = false;
        lastCallBondByAddress = false;
        lastCallBondedSources.clear();
        for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); i++)
        {
            if (candidate.Parameters[i].IsBond && !matched[i].CallerName.empty())
            {
                lastCallIsBonded = true;
                lastCallBondedSources.push_back(matched[i].CallerName);
            }
        }

        // A C++ closure result (value or reference adapter) carries the argument's env, and with
        // it every by-reference capture: the result keeps the argument's bond.
        if (candidate.CxxClosureResult != FunctionSymbol::CxxClosureResultKind::None)
            for (size_t i = 0; i < matched.size(); ++i)
                for (const auto* sources : { &matched[i].BondedSources,
                                             &matched[i].LambdaReferenceCaptureNames })
                    for (const auto& source : *sources)
                    {
                        lastCallIsBonded = true;
                        if (std::find(lastCallBondedSources.begin(), lastCallBondedSources.end(),
                                      source) == lastCallBondedSources.end())
                            lastCallBondedSources.push_back(source);
                    }

        // A bonded argument the callee hands back keeps its bond: the result still borrows the
        // caller's frame, so the escape checks must see the sources on the call result.
        if (candidate.Function != nullptr && !candidate.Function->isVarArg())
        {
            size_t expandedParams = 0;
            const bool useRecipeSlots = candidate.External && candidate.Recipe.hasLowering
                && candidate.Recipe.paramSlots.size() == candidate.Parameters.size();
            if (useRecipeSlots)
            {
                for (const auto& slot : candidate.Recipe.paramSlots)
                    expandedParams += SlotLLVMParamCount(slot);
            }
            else
            {
                for (const auto& param : candidate.Parameters)
                    expandedParams += ParameterCarriesRawArrayCount(param) ? 2u : 1u;
            }
            size_t trailingRawCount = (!candidate.External
                && ReturnCarriesRawArrayCount(candidate.ReturnType)) ? 1u : 0u;
            if (candidate.Function->arg_size() >= expandedParams + trailingRawCount)
            {
                unsigned llvmParamIndex = (unsigned)(candidate.Function->arg_size()
                    - expandedParams - trailingRawCount);
                for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); i++)
                {
                    const unsigned slotCount = useRecipeSlots
                        ? SlotLLVMParamCount(candidate.Recipe.paramSlots[i])
                        : (ParameterCarriesRawArrayCount(candidate.Parameters[i]) ? 2u : 1u);
                    const bool closureResultBorrowsClosureArg =
                        candidate.Function->getReturnType() == GetClosureFatPtrType()
                        && i < argList.size() && argList[i] != nullptr
                        && argList[i]->getType() == GetClosureFatPtrType();
                    if (matched[i].IsBonded && !matched[i].BondedSources.empty()
                        && (closureResultBorrowsClosureArg
                            || ParameterMayReachReturn(candidate.Function, llvmParamIndex)))
                    {
                        lastCallIsBonded = true;
                        for (const auto& source : matched[i].BondedSources)
                            if (std::find(lastCallBondedSources.begin(), lastCallBondedSources.end(),
                                          source) == lastCallBondedSources.end())
                                lastCallBondedSources.push_back(source);
                    }
                    llvmParamIndex += slotCount;
                }
            }
        }

        // A bonded closure passed by value cannot be kept by a callee whose parameter summary
        // proves it stores the value beyond this call. Allow only destinations in the source scope.
        if (candidate.Function != nullptr)
        {
            for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); ++i)
            {
                if (i >= argList.size() || argList[i] == nullptr
                    || argList[i]->getType() != GetClosureFatPtrType()
                    || !matched[i].IsBonded || matched[i].BondedSources.empty()) continue;
                const auto argIndex = CFlatParameterLLVMIndex(candidate, (unsigned)i);
                const bool stores = argIndex.has_value()
                    && FunctionArgumentDefinitelyStoresOutsideCall(candidate.Function,
                                                                   *argIndex, true);
                if (!stores) continue;

                if (!bondedDestinationWithinSources(i))
                    LogErrorMessage(
                        "bonded value cannot be stored in a struct field or through a pointer - bond lifetime would be untrackable",
                        {});
            }
        }

        // A consuming closure bound to a DECLARED closure PARAMETER: the parameter's registered
        // type cannot adopt the inferred sink, so the callee consumes and the caller frees again.
        for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size(); i++)
        {
            int lostSink = FindLostClosureSinkParam(candidate.Parameters[i],
                                                    matched[i].TypeAndValue);
            if (lostSink < 0) continue;
            LogRawError(DescribeLostClosureSink(candidate.Parameters[i], (size_t)lostSink,
                std::format("parameter '{}' of '{}'",
                            candidate.Parameters[i].VariableName, diagnosticFunctionName)));
        }

        // Retire move temporaries and mark the source moved after the call.
        if (candidate.ReturnsAliasOfByValueParam && !candidate.ReturnsAlias && !candidate.External)
        {
            if (transferParams == &candidate.Parameters)
            {
                transferParamsStorage = candidate.Parameters;
                transferParams = &transferParamsStorage;
            }
            for (auto& param : transferParamsStorage)
                if (param.IsReturnInferredSink && !param.IsWriteInferredSink && !param.Pointer
                    && ResolveTypeAlias(param.TypeName) == ResolveTypeAlias(candidate.ReturnType.TypeName))
                    param.IsReturnInferredSink = false;
        }
        ApplyMoveParamTransfer(functionName, *transferParams, matched,
                               true, candidate.IsMethod, false, candidate.IsCxx);

        // A temp's `unique` field handed to a PLAIN `T*` parameter. Runs AFTER the sink reject
        // above, so `unique` / `move` parameters never reach the callee-side question.
        RecordTempUniqueFieldArgs(result, functionName, matched);

        // Register a closure-returning call RESULT as an owned closure temp (lambda Option A),
        // mirroring how a lambda LITERAL is tracked at creation. A binding site (decl-init /
        // assignment / field store / return) calls UnregisterOwnedClosureTemp so only the owner
        // frees it; a result used INLINE (invoked directly, or passed by value as an argument) and
        // never bound is freed by FlushOwnedClosureTemps at end-of-full-expression. Exclude the
        // `copy` clone - its result is always consumed by an owner or stored into a struct field by
        // the synthesized memberwise copy, so flushing it would double-free a now-owned field.
        // A monomorphized generic `T` return (e.g. queue<Lambda>::dequeue) has a bare-T static
        // ReturnType, not IsFunctionPointer, yet the runtime value IS a closure fat struct. Gate on
        // the concrete LLVM type so the returned env temp is cleaned up at end-of-expr (no leak).
        // An `alias T` BORROW return (e.g. queue<Lambda>::peek) must NOT be registered - freeing a
        // borrowed env would double-free the slot the container still owns.
        if (result != nullptr
            && functionName != "copy"
            && !resultIsAlias
            && result->getType() == GetClosureFatPtrType())
            RegisterOwnedClosureTemp(result);

        // Register an owned-string-returning call RESULT as an owned string temp, mirroring the
        // closure case above and TrackOwnedStringOperatorResult (operator+). A binding site
        // (decl-init / assignment / field store / move-param / return) calls
        // UnregisterOwnedStringTemp so only the owner frees it; a result used INLINE - passed by
        // value as a borrow (non-move 'string') argument, or as an expression statement - is never
        // bound and would otherwise leak, so it is freed by FlushOwnedStringTemps at end-of-full-
        // expression. Exclude the 'copy' clone: the synthesized memberwise copy stores its result
        // straight into a struct field (GetOrCreateMemberwiseCopy), bypassing the assignment-path
        // unregister, so flushing it would double-free a now-owned field - same reasoning as closures.
        // A fresh native operator string can own a buffer without a ReturnsOwned signature fact.
        const bool freshNativeOperatorStringResult = allowOperatorAliasReturnStringTemp
            && !candidate.IsCxx && !candidate.External
            && !candidate.ReturnsAlias && !candidate.ReturnsAliasOfByValueParam
            && !resultIsAlias;
        if (result != nullptr
            && (candidate.ReturnsOwned || aliasStringTempMayOwn || freshNativeOperatorStringResult)
            && functionName != "copy"
            && result->getType() == llvm::StructType::getTypeByName(*context, "string"))
            RegisterOwnedStringTemp(result);

        return result;
    }

llvm::Function* LLVMBackend::GetFunction(const std::string& functionName)
{
        // A C++ free function whose signature binding was deferred to first use.
        TryBindCxxFunction(functionName);
        auto functionSym = functionTable.find(functionName);

        if (functionSym != functionTable.end() && !functionSym->second.empty())
        {
            return functionSym->second.front().Function;
        }

        return module->getFunction(functionName);
    }

bool LLVMBackend::HasFunctionWithMoveFlags(std::string functionName, const std::vector<TypeAndValue::FuncPtrParam>& expectedParams) const
{
        functionName = ResolveQualifiedName(functionName);
        auto it = functionTable.find(functionName);
        if (it == functionTable.end()) return true;  // unknown - leave to other mechanisms
        bool sawCountMatch = false;
        for (const auto& sym : it->second)
        {
            if (sym.IsMethod) continue;
            if (sym.Parameters.size() != expectedParams.size()) continue;
            sawCountMatch = true;
            bool ok = true;
            for (size_t i = 0; i < sym.Parameters.size(); i++)
                if (sym.Parameters[i].IsMove != expectedParams[i].IsMove) { ok = false; break; }
            if (ok) return true;
        }
        // No exact-count overload exists -> not a 'move-modifier' problem; let other type-check paths handle.
        return !sawCountMatch;
    }

bool LLVMBackend::RejectAliasParamFuncPtrBind(const std::string& functionName,
                                              const FunctionSymbol& sym,
                                              const TypeAndValue* destSig)
{
        // A non-pointer `alias` param is passed as a pointer to the caller's object. A thin
        // destination that also declares the param alias takes that address too; any other door is refused.
        for (size_t i = 0; i < sym.Parameters.size(); ++i)
        {
            const auto& p = sym.Parameters[i];
            if (!ParameterIsAliasByPointer(p)) continue;
            // Only when the thin destination keeps the plain CFlat ABI; a C-ABI thunk would not.
            if (destSig != nullptr && destSig->IsThinFnPtr() && i < destSig->FuncPtrParams.size()
                && destSig->FuncPtrParams[i].IsAlias)
            {
                TypeAndValue destRet;
                std::vector<TypeAndValue> destParams;
                UnpackFuncPtrSignature(*destSig, destRet, destParams);
                AbiRecipe destRecipe;
                if (!ThinFnPtrUsesCAbi(destRet, destParams, destRecipe)) continue;
            }
            LogErrorMessage(
                "function '{}' cannot be used as a function pointer: its parameter '{}' is "
                "'{}', which is passed as a reference to the caller's object and has no "
                "function-pointer spelling. Declare the parameter '{}' instead, or drop '{}'",
                { SpellFunctionSymbol(*this, functionName), p.VariableName,
                  "alias " + SpellType(*this, p), SpellType(*this, p) + "*", "alias" });
            return true;
        }
        // A C-linkage definition with a CFlat body destroys its owning by-value params, but only a
        // direct call hands the argument over; an indirect call would leave the caller freeing it too.
        if (sym.External && sym.HasCFlatBody)
            for (const auto& p : sym.Parameters)
            {
                if (!CFlatExternOwnsByValueParam(p)) continue;
                LogErrorMessage(
                    "function '{}' cannot be used as a function pointer: its 'extern' definition "
                    "owns and destroys its by-value parameter '{}' of type '{}', which only a direct "
                    "call hands over. Declare the parameter '{}', or call '{}' directly",
                    { SpellFunctionSymbol(*this, functionName), p.VariableName, SpellType(*this, p),
                      "move " + SpellType(*this, p), SpellFunctionSymbol(*this, functionName) });
                return true;
            }
        return false;
    }

bool LLVMBackend::RejectExternMoveCountFuncPtrBind(const std::string& functionName,
        const FunctionSymbol& sym, const TypeAndValue* destSig)
{
        if (!sym.External || !sym.HasCFlatBody || destSig == nullptr
            || !destSig->IsFunctionPointer)
            return false;
        for (size_t i = 0; i < sym.Parameters.size() && i < destSig->FuncPtrParams.size(); ++i)
        {
            const auto& param = sym.Parameters[i];
            const auto& slot = destSig->FuncPtrParams[i];
            if (!ParameterCarriesRawArrayCount(param) || !slot.Pointer || !slot.IsMove) continue;
            LogError(std::format(
                "cannot bind extern function '{}' to function-pointer type '{}': "
                "parameter '{}' is '{}', which requires a hidden array-count slot that "
                "the extern C ABI does not provide",
                SpellFunctionSymbol(*this, functionName), FuncPtrSpellingOf(*destSig),
                param.VariableName, SpellType(*this, param)));
            return true;
        }
        return false;
    }

bool LLVMBackend::RejectFuncPtrBind(const std::string& functionName, const FunctionSymbol& sym,
                                    const TypeAndValue* moveDestSig,
                                    const TypeAndValue* aliasDestSig, bool aliasFirst,
                                    bool stopOnAliasResult)
{
        if (aliasFirst)
        {
            const bool aliasRejected = RejectAliasParamFuncPtrBind(functionName, sym, aliasDestSig);
            if (aliasRejected && stopOnAliasResult) return true;
            return RejectExternMoveCountFuncPtrBind(functionName, sym, moveDestSig);
        }
        if (RejectExternMoveCountFuncPtrBind(functionName, sym, moveDestSig)) return true;
        return RejectAliasParamFuncPtrBind(functionName, sym, aliasDestSig) && stopOnAliasResult;
}

llvm::Function* LLVMBackend::GetFunctionForFuncPtr(std::string functionName, int expectedParamCount,
                                          const std::vector<TypeAndValue::FuncPtrParam>* expectedParams,
                                          const TypeAndValue* destSig,
                                          bool compareReturnOwnership)
{
        functionName = ResolveQualifiedName(functionName);
        auto it = functionTable.find(functionName);
        if (it == functionTable.end() || it->second.empty())
            return module->getFunction(functionName);

        std::vector<const FunctionSymbol*> viable;
        for (const auto& sym : it->second) viable.push_back(&sym);

        if (destSig != nullptr && !destSig->FuncPtrReturnTypeName.empty())
        {
            // The DESCRIBE function is the rule: asking it keeps the verdict and the message from
            // ever disagreeing about which overloads were refused and why.
            std::vector<const FunctionSymbol*> bindable;
            for (auto* sym : viable)
                if (DescribeFuncPtrBindMismatch(functionName, FuncPtrSigOfSymbol(*sym), *destSig,
                                                compareReturnOwnership).empty())
                    bindable.push_back(sym);
            if (bindable.empty())
            {
                LogRawError(DescribeFuncPtrBindMismatch(functionName,
                    FuncPtrSigOfSymbol(*viable.front()), *destSig, compareReturnOwnership));
            }
            else
            {
                // A C import and its hand-written CFlat declaration can register the same
                // underlying symbol twice; that is one callable, not an ambiguous overload.
                std::vector<const FunctionSymbol*> distinct;
                for (const auto* sym : bindable)
                {
                    bool duplicate = std::any_of(distinct.begin(), distinct.end(), [&](const auto* prior) {
                        return (sym->Function != nullptr && sym->Function == prior->Function)
                            || (sym->Function == nullptr && prior->Function == nullptr
                                && sym->UniqueName == prior->UniqueName);
                    });
                    if (!duplicate) distinct.push_back(sym);
                }
                bindable = std::move(distinct);
                if (bindable.size() > 1)
                {
                    auto signatureScore = [&](const FunctionSymbol* sym) {
                        std::vector<FuncPtrComponent> actual, expected;
                        if (!FuncPtrSignatureOf(FuncPtrSigOfSymbol(*sym), actual)
                            || !FuncPtrSignatureOf(*destSig, expected)
                            || actual.size() != expected.size())
                            return std::numeric_limits<int>::max();
                        int score = 0;
                        for (size_t i = 0; i < actual.size(); ++i)
                        {
                            const auto& a = actual[i];
                            const auto& b = expected[i];
                            if (a.Known && b.Known
                                && (a.Canon != b.Canon
                                    || (!a.ScalarPointeeClass.empty()
                                        && !b.ScalarPointeeClass.empty()
                                        && a.ScalarPointeeClass != b.ScalarPointeeClass)
                                    || (a.PointerDepth > 0 && b.PointerDepth > 0
                                        && a.PointerDepth != b.PointerDepth)
                                    || (!a.StructKey.empty() && !b.StructKey.empty()
                                        && a.StructKey != b.StructKey)))
                                ++score;
                        }
                        return score;
                    };
                    int bestScore = std::numeric_limits<int>::max();
                    for (const auto* sym : bindable)
                        bestScore = std::min(bestScore, signatureScore(sym));
                    std::erase_if(bindable, [&](const FunctionSymbol* sym) {
                        return signatureScore(sym) != bestScore;
                    });
                }
                viable = std::move(bindable);
            }
        }

        const auto& overloads = viable;
        // A bare name resolves through here on the ORDINARY call path too, so the alias-param
        // rejection fires only when a function-pointer destination is actually being bound.
        const bool bindingFuncPtr = expectedParams != nullptr
            || (destSig != nullptr && !destSig->FuncPtrReturnTypeName.empty());
        auto chosen = [&](const FunctionSymbol* sym) -> llvm::Function* {
            if (bindingFuncPtr && sym->IsCxx && sym->IsDeleted)
                LogError("clang: attempt to use a deleted function");
            if (bindingFuncPtr && RejectFuncPtrBind(functionName, *sym, destSig, destSig,
                                                     /*aliasFirst*/ true,
                                                     /*stopOnAliasResult*/ false))
                return nullptr;
            // Taking the address is as unsafe as calling it - the eventual indirect call has
            // no landing pad either.
            if (bindingFuncPtr) RejectThrowingCxxFunction(*sym, functionName);
            if (bindingFuncPtr && sym->IsCxx && sym->Function != nullptr)
                ValidateCxxDemand(sym->Function->getName().str());
            return sym->Function;
        };
        if (overloads.size() == 1)
            return chosen(overloads.front());

        // When expectedParams is provided, prefer the overload whose per-param IsMove flags match exactly.
        auto moveFlagsMatch = [&](const FunctionSymbol& sym) -> bool {
            if (!expectedParams) return true;
            if (sym.Parameters.size() != expectedParams->size()) return false;
            for (size_t i = 0; i < sym.Parameters.size(); i++)
                if (sym.Parameters[i].IsMove != (*expectedParams)[i].IsMove) return false;
            return true;
        };

        // Rank a named overload set as a call with arguments of the destination signature.
        // Only one unique exact winner narrows the binding candidates; conversions and ties keep
        // the existing ambiguity behavior.
        if (destSig != nullptr && !destSig->FuncPtrReturnTypeName.empty())
        {
            std::vector<NamedVariable> expectedArguments;
            expectedArguments.reserve(destSig->FuncPtrParams.size());
            for (const auto& param : destSig->FuncPtrParams)
            {
                TypeAndValue argumentType;
                if (param.FunctionTypeSignature)
                    argumentType = *param.FunctionTypeSignature;
                else
                    argumentType.TypeName = param.TypeName;
                argumentType.Pointer = param.Pointer;
                argumentType.IsArrayView = param.IsArrayView;
                argumentType.PointerDepth = param.PointerDepth;
                argumentType.ElemPointer = param.Pointer && param.PointerDepth >= 2;
                argumentType.ConstMask = param.ConstMask < 0
                    ? 0 : static_cast<uint32_t>(param.ConstMask);
                NamedVariable argument;
                argument.TypeAndValue = argumentType;
                argument.BaseType = GetType(argumentType);
                argument.OriginalArgumentType = argumentType;
                argument.HasOriginalArgumentType = true;
                argument.InferSourceTypeName = argumentType.TypeName;
                expectedArguments.push_back(std::move(argument));
            }

            std::vector<const FunctionSymbol*> exactMatches;
            for (const auto* sym : overloads)
            {
                if (sym->IsMethod || !moveFlagsMatch(*sym)
                    || sym->Parameters.size() != expectedArguments.size()
                    || (expectedParamCount >= 0
                        && static_cast<int>(sym->Parameters.size()) != expectedParamCount))
                    continue;
                bool exactParameterTypes = true;
                for (size_t i = 0; i < expectedArguments.size(); ++i)
                {
                    const TypeAndValue& expectedType = expectedArguments[i].TypeAndValue;
                    const TypeAndValue& candidateType = sym->Parameters[i];
                    if (expectedType.ToUniqueString(*this) != candidateType.ToUniqueString(*this)
                        || expectedType.Pointer != candidateType.Pointer
                        || expectedType.IsArrayView != candidateType.IsArrayView
                        || expectedType.ValuePointerDepth() != candidateType.ValuePointerDepth()
                        || expectedType.ConstMask != candidateType.ConstMask
                        || expectedType.IsAlias != candidateType.IsAlias)
                    {
                        exactParameterTypes = false;
                        break;
                    }
                }
                if (!exactParameterTypes) continue;
                auto matchedArguments = MatchFunction(expectedArguments, sym->Parameters,
                    sym->Variadic, true, &sym->DefaultArguments);
                if (matchedArguments.size() != expectedArguments.size()) continue;
                std::vector<std::pair<std::vector<NamedVariable>, FunctionSymbol>> oneCandidate = {
                    { std::move(matchedArguments), *sym }
                };
                bool exact = false;
                ComputeOverloadFunction(oneCandidate, nullptr, nullptr, &exact);
                if (exact) exactMatches.push_back(sym);
            }
            if (exactMatches.size() == 1)
                viable = { exactMatches.front() };
        }

        if (destSig != nullptr && !destSig->FuncPtrReturnTypeName.empty())
        {
            size_t matching = 0;
            size_t sameArity = 0;
            for (const auto* sym : overloads)
            {
                if (sym->IsMethod) continue;
                if (expectedParamCount >= 0 && (int)sym->Parameters.size() != expectedParamCount) continue;
                ++sameArity;
                if (moveFlagsMatch(*sym)) ++matching;
            }
            if (matching > 1 || (matching == 0 && sameArity > 1))
                LogErrorMessage("ambiguous overload of '{}' matches function type '{}'",
                    { functionName, FuncPtrSpellingOf(*destSig) });
        }

        // Pass 1: non-method, param count + move flags match.
        for (const auto* sym : overloads)
        {
            if (sym->IsMethod) continue;
            if (expectedParamCount >= 0 && (int)sym->Parameters.size() != expectedParamCount) continue;
            if (!moveFlagsMatch(*sym)) continue;
            return chosen(sym);
        }
        // Pass 2: non-method, count only (legacy behavior when no expectedParams).
        for (const auto* sym : overloads)
        {
            if (sym->IsMethod) continue;
            if (expectedParamCount < 0 || (int)sym->Parameters.size() == expectedParamCount)
                return chosen(sym);
        }
        // Fallback: any overload whose effective (non-self) param count matches.
        for (const auto* sym : overloads)
        {
            int effectiveCount = sym->IsMethod ? (int)sym->Parameters.size() - 1 : (int)sym->Parameters.size();
            if (expectedParamCount < 0 || effectiveCount == expectedParamCount)
                return chosen(sym);
        }
        return chosen(overloads.front());
    }

LLVMBackend::NamedVariable LLVMBackend::GetLocalVariable(const std::string& name)
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            auto& nameVal = stackFrame.namedVariable;
            auto result = nameVal.find(name);

            if (result != nameVal.end())
            {
                auto nv = result->second;
                nv.CallerName = name;
                return nv;
            }
        }

        return {};
    }

LLVMBackend::NamedVariable LLVMBackend::GetScopedLocalOrArgument(const std::string& name)
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = stackFrame.namedVariable.find(name); it != stackFrame.namedVariable.end())
            {
                auto nv = it->second;
                nv.CallerName = name;
                return nv;
            }
            if (auto it = stackFrame.functionArgument.find(name); it != stackFrame.functionArgument.end())
            {
                auto nv = it->second;
                nv.CallerName = name;
                return nv;
            }
        }

        return {};
    }

bool LLVMBackend::IsFunctionParameter(const std::string& name) const
{
        if (name.empty()) return false;
        for (const auto& frame : stackNamedVariable)
            if (frame.functionArgument.find(name) != frame.functionArgument.end())
                return true;
        return false;
    }

auto LLVMBackend::FindThisArgIt(const std::map<std::string, NamedVariable>& args)
        -> std::map<std::string, NamedVariable>::const_iterator
{
        for (auto it = args.begin(); it != args.end(); ++it)
            if (it->first.ends_with("__"))
                return it;
        return args.end();
    }

const LLVMBackend::NamedVariable* LLVMBackend::FindImplicitThisField(
    const std::string& name, const StructData** outStruct, int* outIndex,
    const BitfieldInfo** outBitfield)
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            const auto& functionArguments = stackFrame.functionArgument;
            if (functionArguments.empty())
                continue;

            auto thisIt = FindThisArgIt(functionArguments);
            if (thisIt == functionArguments.end())
                return nullptr;

            const auto& memberStructName = thisIt->first;
            auto truncName = memberStructName.substr(0, memberStructName.size() - 2);
            auto findResult = dataStructures.find(truncName);
            if (findResult == dataStructures.end())
                return nullptr;

            int count = 0;
            for (const auto& structField : findResult->second.StructFields)
            {
                if (structField.VariableName == name)
                {
                    if (outStruct != nullptr) *outStruct = &findResult->second;
                    if (outIndex != nullptr)  *outIndex = count;
                    return &thisIt->second;
                }
                count++;
            }
            // Bitfields are not in StructFields (PackBitfields folds them into synthesized
            // storage slots), so the declared name only appears in the Bitfields side-table.
            for (const auto& bf : findResult->second.Bitfields)
            {
                if (bf.Name == name)
                {
                    if (outStruct != nullptr)   *outStruct = &findResult->second;
                    if (outBitfield != nullptr) *outBitfield = &bf;
                    return &thisIt->second;
                }
            }
            return nullptr;
        }

        return nullptr;
    }

bool LLVMBackend::HasMemberVariable(const std::string& name)
{
        return FindImplicitThisField(name, nullptr, nullptr) != nullptr;
    }

LLVMBackend::NamedVariable LLVMBackend::GetMemberVariable(const std::string& name)
{
        const StructData* structData = nullptr;
        int count = 0;
        const BitfieldInfo* bitfield = nullptr;
        const NamedVariable* thisArg = FindImplicitThisField(name, &structData, &count, &bitfield);
        if (thisArg == nullptr)
            return {};

        // Storage is either an alloca-of-struct (constructor) or an alloca-of-ptr (method param).
        // For the latter, load through it to get the actual struct pointer before GEP.
        llvm::Value* memberStructInstance = thisArg->Storage;
        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(memberStructInstance))
        {
            if (alloca->getAllocatedType()->isPointerTy())
                memberStructInstance = CreateLoad(alloca);
        }

        const auto& sd = *structData;
        // Bare bitfield read through the implicit 'this': GEP to the packed storage word and
        // reuse the same emitter the explicit `this.f` door uses, so read and write agree.
        if (bitfield != nullptr)
        {
            const auto& storageField = sd.StructFields[bitfield->StorageFieldIndex];
            auto* storagePtr = sd.IsUnion ? memberStructInstance
                : CreateStructGEP(sd.StructType, memberStructInstance,
                                  bitfield->StorageFieldIndex);
            return EmitBitfieldRead(storagePtr, GetType(storageField), *bitfield, "", "");
        }

        const auto& structField = sd.StructFields[count];
        NamedVariable namedVar;
        auto* fieldLLVMType = GetType(structField);
        if (sd.IsUnion)
        {
            // Promoted fields from an anonymous struct can sit beyond offset zero.
            namedVar.Storage = sd.CxxOffsetLayout && (unsigned)count < sd.CxxFieldOffsets.size()
                && sd.CxxFieldOffsets[count] != 0
                ? CreateCxxFieldGEP(sd, memberStructInstance, (unsigned)count)
                : memberStructInstance;
            namedVar.UnionFieldType = fieldLLVMType;
            namedVar.Primary = CreateLoad(fieldLLVMType, namedVar.Storage);
        }
        else
        {
            namedVar.Storage = CreateCxxFieldGEP(sd, memberStructInstance, (unsigned)count);
            // A plain fixed-array field keeps only its storage (as 'this.f'), so the bare name decays;
            // element-pointer arrays (T*[N], unique<T>[N]) keep the load and their clean refusal.
            const bool plainArrayField = llvm::isa<llvm::ArrayType>(fieldLLVMType)
                && !structField.Pointer && !structField.IsUnique && !IsCoreUniqueType(structField.TypeName);
            if (plainArrayField)
                namedVar.Primary = nullptr;
            else
                namedVar.Primary = CreateLoad(fieldLLVMType, namedVar.Storage);
        }
        namedVar.BaseType = namedVar.Primary ? namedVar.Primary->getType() : fieldLLVMType;
        namedVar.TypeAndValue = structField;
        namedVar.RootIsBorrowedThisField = true;
        namedVar.ThisFieldPath = name;
        // Preserve unique-field provenance across a later cast so a bare
        // self-field read (`(Res*)p` inside a method) stays a tracked alias.
        bool isUniqueField = (structField.IsUnique && structField.Pointer)
            || (IsCoreUniqueType(structField.TypeName) && !structField.Pointer);
        if (isUniqueField && namedVar.Primary != nullptr)
        {
            namedVar.IsUniqueFieldAlias = true;
            RegisterUniqueFieldRead(namedVar.Primary, namedVar.Storage);
        }
        // Field declared `alignas(_, N)`: stamp the block alignment so a bare
        // `delete field` inside a member (e.g. the destructor) frees via
        // __delete_aligned. GetMemberVariable purposely omits OwningStructName.
        namedVar.AllocAlignment = structField.AllocAlignValue;
        return namedVar;
    }

LLVMBackend::NamedVariable LLVMBackend::GetCurrentMemberThis(const std::string& functionName)
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            const auto& functionArguments = stackFrame.functionArgument;
            if (functionArguments.empty())
                continue;

            auto thisIt = FindThisArgIt(functionArguments);
            if (thisIt == functionArguments.end())
                break;

            const auto& thisArgName = thisIt->first;
            std::string structName = thisArgName.substr(0, thisArgName.size() - 2);

            auto funcIt = functionTable.find(functionName);
            if (funcIt == functionTable.end())
                break;

            for (const auto& sym : funcIt->second)
            {
                if (!sym.Parameters.empty() &&
                    sym.Parameters[0].TypeName == structName &&
                    sym.Parameters[0].Pointer)
                {
                    NamedVariable thisVar = thisIt->second;
                    thisVar.TypeAndValue.VariableName = "";
                    return thisVar;
                }
            }
            break;
        }
        return {};
    }

LLVMBackend::NamedVariable LLVMBackend::GetThisPointer()
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            const auto& functionArguments = stackFrame.functionArgument;
            if (functionArguments.empty())
                continue;

            auto thisIt = FindThisArgIt(functionArguments);
            if (thisIt == functionArguments.end())
                break;  // first frame with arguments but no 'this' -> not a member body
            const auto& [key, nv] = *thisIt;
            std::string structName = key.substr(0, key.size() - 2);
            if (!IsDataStructure(structName))
                break;
            auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(nv.Storage);
            if (alloca && alloca->getAllocatedType()->isPointerTy())
            {
                NamedVariable thisVar = nv;
                thisVar.CallerName = "this";
                thisVar.TypeAndValue.TypeName = structName;
                thisVar.TypeAndValue.Pointer = true;
                thisVar.IsThisReceiver = true;
                return thisVar;
            }

            // Constructors register `this` as the pointer to their in-progress value.
            auto directThis = functionArguments.find("this");
            if (directThis == functionArguments.end() || directThis->second.Primary == nullptr)
                break;
            NamedVariable thisVar = directThis->second;
            thisVar.CallerName = "this";
            thisVar.TypeAndValue.TypeName = structName;
            thisVar.TypeAndValue.Pointer = true;
            thisVar.IsThisReceiver = true;
            return thisVar;
        }
        return {};
    }

bool LLVMBackend::IsCoreUniqueTemplate(const std::string& templateName) const
{
        return templateName == "unique" && gts.coreGenericTemplates.count("unique") != 0;
}

bool LLVMBackend::IsCoreUniqueType(const std::string& typeName) const
{
        std::string_view base = MangledBase(typeName);
        if (base == typeName || base != "unique" || typeName.size() <= base.size() + 1)
            return false;
        // The parser and generic-instantiation queue ask this before the wrapper struct is
        // materialized. The reserved mangling plus the imported core template is sufficient.
        return IsCoreUniqueTemplate(std::string(base));
}

bool LLVMBackend::IsNativeCallSiteDefaultParam(const TypeAndValue& param) const
{
        if (param.IsRvalueRef || param.TypeName.empty()) return false;
        if (!param.Pointer && !param.IsAlias && param.IsPrimitive()) return false;
        return !IsCxxRecord(param.TypeName);
}

bool LLVMBackend::TypeCanCarryBorrow(const TypeAndValue& type, int depth) const
{
        if (type.Pointer || type.IsAlias || type.IsArrayView || type.IsRvalueRef || type.IsInterface)
            return true;
        if (type.IsPrimitive() || type.TypeName == "string" || IsCoreUniqueType(type.TypeName))
            return false;
        auto found = dataStructures.find(type.TypeName);
        if (found == dataStructures.end())
        {
            // An enum or other scalar-lowered name carries nothing; anything unknown is assumed to.
            auto* lowered = GetType(type);
            return lowered == nullptr || !(lowered->isIntegerTy() || lowered->isFloatingPointTy());
        }
        if (depth > 8) return true;
        for (const auto& field : found->second.StructFields)
            if (TypeCanCarryBorrow(field, depth + 1)) return true;
        return false;
}

bool LLVMBackend::IsCoreArrayType(const std::string& typeName) const
{
        std::string_view base = MangledBase(typeName);
        if (base == typeName || base != "array" || typeName.size() <= base.size() + 1)
            return false;
        return gts.coreGenericTemplates.count("array") != 0;
}

bool LLVMBackend::IsMoveOrCoreUniqueValue(const TypeAndValue& t) const
{
        return t.IsMove || (!t.Pointer && IsCoreUniqueType(t.TypeName));
}

bool LLVMBackend::IsCoreUniqueToRawPointer(const NamedVariable& arg, const TypeAndValue& param) const
{
        if (arg.TypeAndValue.Pointer) return false;
        // R5: a `unique T*` on a C++ class is std::unique_ptr<T>; it borrows to T* the same way.
        const std::string cxxPointee = CxxUniquePtrPointee(arg.TypeAndValue.TypeName);
        if (cxxPointee.empty() && (!IsCoreUniqueType(arg.TypeAndValue.TypeName)
            || MangledGenericArgument(*this, arg.TypeAndValue.TypeName).empty()))
            return false;
        const std::string argPointee = !cxxPointee.empty() ? cxxPointee
            : MangledGenericArgument(*this, arg.TypeAndValue.TypeName);
        // Interface arm: unique<IShape> borrows to a plain IShape parameter through get().
        if (!param.Pointer)
            return param.IsFatInterfaceValue()
                && argPointee == param.TypeName;
        TypeAndValue uniquePointee;
        uniquePointee.TypeName = argPointee;
        uniquePointee.Pointer = true;
        if (param.ElemPointer) return false;
        if (uniquePointee.TypeName == param.TypeName) return true;

        // Releasing an owner yields its pointee pointer first; that raw pointer then takes the
        // same public derived-to-base standard conversion as a raw pointer argument.
        if (IsCxxDerivedToBasePointer(uniquePointee, param)) return true;

        // Generic substitutions may spell the same C-equivalent pointee as `i32` in
        // unique<T> and `int` in the instantiated method parameter. Compare their value
        // identities through the normal integer-width rules before applying the pointer
        // adaptation, so all generic methods share this borrow path.
        TypeAndValue uniquePointeeValue;
        uniquePointeeValue.TypeName = uniquePointee.TypeName;
        TypeAndValue paramPointee = param;
        paramPointee.Pointer = false;
        paramPointee.ElemPointer = false;
        return uniquePointeeValue.IsTypeMatch(paramPointee);
}

bool LLVMBackend::IsRawPointerToCoreUnique(const NamedVariable& arg, const TypeAndValue& param) const
{
        if (param.Pointer || !IsCoreUniqueType(param.TypeName)
            || MangledGenericArgument(*this, param.TypeName).empty())
            return false;
        const std::string paramPointee = MangledGenericArgument(*this, param.TypeName);
        bool nullPointer = arg.Primary != nullptr && llvm::isa<llvm::ConstantPointerNull>(arg.Primary);
        if (!nullPointer && arg.Primary == nullptr && arg.TypeAndValue.TypeName.empty()
            && arg.Storage != nullptr && arg.BaseType != nullptr && arg.BaseType->isPointerTy())
            nullPointer = true;
        if (nullPointer)
            return true;
        // Interface arm: unique<IShape> is constructed from any implementor pointer or from an
        // IShape value, exactly as the explicit `unique<IShape>(new Sq())` spelling resolves.
        if (IsInterfaceType(paramPointee))
        {
            const std::string& ifaceName = paramPointee;
            if (arg.TypeAndValue.TypeName == ifaceName) return true;
            if (arg.TypeAndValue.Pointer
                && StructImplementsInterface(arg.TypeAndValue.TypeName, ifaceName))
                return true;
            std::string elemName = FindValueElementTypeName(arg.Primary);
            if (!elemName.empty()
                && (elemName == ifaceName || StructImplementsInterface(elemName, ifaceName)))
                return true;
            if (const auto* owned = FindOwnedNewTemp(arg.Primary);
                owned != nullptr && StructImplementsInterface(owned->TypeName, ifaceName))
                return true;
            return false;
        }
        const TypeAndValue uniquePointee = [&]() {
            TypeAndValue value;
            value.TypeName = paramPointee;
            value.Pointer = true;
            return value;
        }();
        auto matchesRawPointer = [&](llvm::Value* value) {
            if (value == nullptr) return false;
            if (FindValueElementTypeName(value) == uniquePointee.TypeName) return true;
            if (const auto* owned = FindOwnedNewTemp(value);
                owned != nullptr && owned->TypeName == uniquePointee.TypeName)
                return true;
            auto* expectedType = GetType(uniquePointee);
            return expectedType != nullptr && value->getType() == expectedType;
        };
        const auto* nullJoin = FindNullCoalesceJoin(arg.Primary);
        if (!arg.TypeAndValue.Pointer && nullJoin == nullptr)
            return false;
        if (!arg.TypeAndValue.Pointer)
        {
            for (const auto& arm : nullJoin->Arms)
                if (!llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arm.Value)
                    && matchesRawPointer(arm.Value))
                    return true;
            return false;
        }
        if (uniquePointee.IsTypeMatch(arg.TypeAndValue)) return true;
        if (matchesRawPointer(arg.Primary)) return true;
        // Fresh `new T()` expressions have no source spelling on their NamedVariable. Their LLVM
        // pointer type still proves the same pointee shape for this ownership constructor.
        auto* expectedType = GetType(uniquePointee);
        return expectedType != nullptr
            && ((arg.BaseType != nullptr && arg.BaseType == expectedType)
                || (arg.Primary != nullptr && arg.Primary->getType() == expectedType));
}

bool LLVMBackend::IsStackValueToCoreUniqueInterface(const NamedVariable& arg,
                                                    const TypeAndValue& param) const
{
        if (param.Pointer || arg.TypeAndValue.Pointer || arg.TypeAndValue.IsInterface)
            return false;
        if (!IsCoreUniqueType(param.TypeName) || param.TypeName.size() <= 8)
            return false;
        const std::string ifaceName = MangledGenericArgument(*this, param.TypeName);
        if (!IsInterfaceType(ifaceName) || arg.TypeAndValue.TypeName.empty())
            return false;
        return StructImplementsInterface(arg.TypeAndValue.TypeName, ifaceName);
}

llvm::Value* LLVMBackend::CreateCoreUniqueFromRawPointerCall(
    const NamedVariable& arg, const TypeAndValue& param)
{
        if (arg.IsExplicitMove && !arg.BorrowedUniqueField.empty())
            LogErrorMessage(
                "cannot 'move' '{}' - it was returned as a borrow of unique field '{}', and moving "
                "the alias does not null the field, so the field's synthesized destructor still "
                "frees the pointee. Pass it to a plain (non-'move') parameter, which borrows, or "
                "pass a value the receiver can own.",
                { arg.CallerName.empty() ? arg.BorrowedOrigin : arg.CallerName,
                  arg.BorrowedUniqueField });
        auto receiver = arg;
        if (receiver.Primary != nullptr && receiver.Primary->getType()->isPointerTy())
            receiver.Primary = AdjustCxxPointerForUniqueAdoption(
                receiver, param, receiver.Primary, "unique pointer adoption");
        // A plain factory result has no owner marker; treat it as the ownership handoff while
        // still rejecting named or explicitly borrowed pointers.
        if (receiver.Storage == nullptr && !receiver.IsBorrowed && !receiver.IsAliasBorrow
            && !receiver.TypeAndValue.IsAlias)
            receiver.IsOwning = true;
        receiver.TypeAndValue.VariableName.clear();
        receiver.IsExplicitMove = false;
        return CreateOverloadedFunctionCall(param.TypeName, { receiver }, true);
}

llvm::Value* LLVMBackend::CreateCoreUniqueRawPointerCall(
    const NamedVariable& arg, const TypeAndValue& param, bool calleeIsCxx)
{
        bool foreignCxxPointerSink = calleeIsCxx && param.Pointer && !param.IsAlias
            && !param.IsRvalueRef && !param.IsCxxRefToPointer && !param.CxxConstRef();
        bool consumesCoreUnique = arg.IsExplicitMove
            && (IsMoveOrCoreUniqueValue(param) || foreignCxxPointerSink);
        bool carriesTempUniqueField = JoinCarriesOwningTempUniqueField(arg.Primary)
            || (arg.FromOwningTempField && arg.OwningTempParent);
        if (consumesCoreUnique && !arg.CallerName.empty())
        {
            RecordNullSet(arg.CallerName);
            MarkVariableExplicitlyMovedNull(arg.CallerName);
        }
        auto receiver = arg;
        // Resolve the wrapper observer/release method through a pointer receiver so a pointee
        // method named `get` cannot win overload scoring.
        auto* wrapperTy = GetType(arg.TypeAndValue);
        llvm::Value* temporaryStorage = nullptr;
        if (receiver.Storage != nullptr)
        {
            receiver.Primary = receiver.Storage;
            receiver.Storage = nullptr;
        }
        else if (receiver.Primary != nullptr && wrapperTy != nullptr
                 && receiver.Primary->getType() == wrapperTy)
        {
            auto* wrapperStorage = AllocaAtEntry(wrapperTy, nullptr, "unique.receiver");
            builder->CreateStore(receiver.Primary, wrapperStorage);
            temporaryStorage = wrapperStorage;
            receiver.Primary = wrapperStorage;
        }
        receiver.BaseType = wrapperTy == nullptr ? receiver.BaseType
            : cflat_llvm::PointerTo(wrapperTy);
        receiver.TypeAndValue.Pointer = true;
        receiver.TypeAndValue.VariableName.clear();
        receiver.IsExplicitMove = false;
        EnsureCxxMemberProjected(arg.TypeAndValue.TypeName,
                                 consumesCoreUnique ? "release" : "get");
        if (!consumesCoreUnique && temporaryStorage != nullptr)
            RegisterBorrowedOwningStructTempAt(arg, temporaryStorage);
        auto* result = CreateOverloadedFunctionCall(consumesCoreUnique ? "release" : "get", { receiver });
        // The getter is an ABI adapter, not a new ownership boundary. Preserve the temporary
        // field ledger across it so a later call/return still rejects the escaping raw pointer.
        if (carriesTempUniqueField)
            RegisterOwningTempUniqueField(result);
        // Keep the provenance link so a diagnostic can still name the source field.
        if (result != nullptr && arg.Primary != nullptr)
            coreUniqueGetterSource_[result] = arg.Primary;
        return result;
}

LLVMBackend::NamedVariable LLVMBackend::GetFunctionArgument(const std::string& name)
{
        for (const auto& stackFrame : std::ranges::reverse_view(stackNamedVariable))
        {
            const auto& nameVal = stackFrame.functionArgument;
            auto result = nameVal.find(name);

            if (result != nameVal.end())
            {
                auto nv = result->second;
                nv.CallerName = name;
                return nv;
            }
        }

        return {};
    }

size_t LLVMBackend::FindVariableScopeDepth(const std::string& name) const
{
        size_t depth = stackNamedVariable.size();
        for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            --depth;
            if (frame.functionArgument.count(name) || frame.namedVariable.count(name))
                return depth;
        }
        return SIZE_MAX;
    }

std::string LLVMBackend::FindActiveBondBorrower(const std::string& sourceName) const
{
        for (const auto& frame : stackNamedVariable)
        {
            for (const auto& [name, nv] : frame.namedVariable)
            {
                if (nv.IsBonded && !nv.BondByAddress)
                {
                    for (const auto& src : nv.BondedSources)
                    {
                        if (src == sourceName)
                            return name;
                    }
                }
            }
        }
        return {};
    }

void LLVMBackend::ClearVariableBond(const std::string& name)
{
        auto* here = builder != nullptr ? builder->GetInsertBlock() : nullptr;
        auto* function = here != nullptr ? here->getParent() : nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                // A rebind in a nested control-flow block is not known to run before every later
                // use of the bonded value. Retire only a same-block store.
                if (it->second.BondDeclBlock == nullptr
                    || it->second.BondDeclBlock != here
                    || it->second.BondDeclFunction != function)
                    return;
                it->second.IsBonded = false;
                it->second.BondedSources.clear();
                it->second.BondDeclBlock = nullptr;
                it->second.BondDeclFunction = nullptr;
                return;
            }
        }
    }

bool LLVMBackend::IsBorrowingContainerElementSink(const std::string& functionName,
        const std::vector<TypeAndValue>& params, size_t paramIndex, bool isMethod) const
{
        // The receiver occupies params[0], so an element slot is never index 0. In every core
        // element-storing method the element is the LAST parameter (`set`/`insert`/dictionary
        // `add` take the index/key first), which pins the slot without a per-method table.
        if (!isMethod || paramIndex == 0 || params.size() < 2) return false;
        if (paramIndex != params.size() - 1) return false;

        std::string receiver = params[0].TypeName;
        if (!params[0].Pointer) return false;
        std::string_view qualifiedView = MangledBase(receiver);
        if (qualifiedView == receiver) return false;   // not a generic instantiation
        // The template key keeps its namespace ("mylib.list"); the method table below is keyed
        // on the bare name.
        std::string qualified(qualifiedView);
        std::string base = qualified;
        if (size_t dot = base.rfind('.'); dot != std::string::npos)
            base = base.substr(dot + 1);
        // Origin gate: only a template DECLARED in a core library file has the borrow semantics
        // this predicate encodes. A user-defined `stack<T>` (or `mylib.list<T>`) owns whatever
        // its own code says it owns and is none of this rule's business.
        if (gts.coreGenericTemplates.count(qualified) == 0) return false;

        // The element-storing methods, exactly as core/list.cb, dictionary.cb, queue.cb and
        // stack.cb declare them. hashset's `add(alias T value)` is deliberately absent: it
        // declares its parameter a borrow and offers no `move` overload for a pointer element,
        // so there would be no remedy to name.
        bool storing =
            (base == "list"       && (functionName == "add" || functionName == "set"
                                      || functionName == "insert"))
            || (base == "dictionary" && (functionName == "add" || functionName == "set"))
            || (base == "queue"      && functionName == "enqueue")
            || (base == "stack"      && functionName == "push");
        if (!storing) return false;

        // Bare pointer element only. `unique` (a real sink), `alias` (the opt-in borrow
        // spelling), an interface fat value and any by-value element all answer false.
        const TypeAndValue& elem = params[paramIndex];
        if (!elem.Pointer || elem.IsArrayView) return false;
        if (elem.IsInterfacePointer || elem.IsFatInterfaceValue() || elem.IsFunctionPointer)
            return false;
        if (elem.IsMove || elem.IsAlias || elem.IsUnique) return false;
        if (elem.IsBorrowOfAliasElement) return false;
        return true;
    }

bool LLVMBackend::IsProvenOwningNamedLocal(const NamedVariable& arg) const
{
        if (arg.IsExplicitMove || arg.TypeAndValue.IsMove) return false;
        if (!arg.TypeAndValue.Pointer || arg.TypeAndValue.IsArrayView) return false;
        if (arg.TypeAndValue.IsUnique) return false;
        if (arg.IsBorrowed || arg.IsAliasBorrow || arg.BorrowsOwnedElement) return false;
        if (!arg.IsOwning) return false;
        // Not live any more: already transferred, or handed to an interface box.
        if (arg.IsMoved || arg.ExplicitlyMovedNull || arg.MovedIntoInterface) return false;
        // A NAMED local of this frame: an rvalue (`new B()`) has no name, a global/static has
        // non-alloca storage, and a parameter (borrowed or `move`) is the caller's business.
        if (arg.CallerName.empty() || !arg.FieldName.empty()) return false;
        if (arg.IsStaticLocal) return false;
        if (arg.Storage == nullptr || !llvm::isa<llvm::AllocaInst>(arg.Storage)) return false;
        if (IsFunctionParameter(arg.CallerName)) return false;
        // The binding must still be the owning one the flags describe.
        if (!IsVariableOwning(arg.CallerName)) return false;
        // A `unique T*` local is an owner with a DECLARED policy: it is the spelling the ruling
        // keeps for "this object is owned here and the container borrows it", so a borrow-add
        // from one is the sanctioned borrow-collection shape and stays legal. The written
        // qualifier lives on the DECLARATION - a read hands out a plain pointer value.
        if (const NamedVariable* decl = FindVariableByStorage(arg.Storage))
            if (decl->TypeAndValue.IsUnique) return false;

        return true;
    }

bool LLVMBackend::IsBarePointerParameter(const TypeAndValue& param) const
{
        if (!param.Pointer || param.IsArrayView) return false;
        if (param.IsInterfacePointer || param.IsFatInterfaceValue() || param.IsFunctionPointer)
            return false;
        if (param.IsMove || param.IsAlias || param.IsUnique) return false;
        if (param.IsBorrowOfAliasElement) return false;
        return true;
    }

bool LLVMBackend::RejectOwningLocalIntoBorrowingContainer(const std::string& functionName,
        const std::vector<TypeAndValue>& params, size_t paramIndex, bool isMethod,
        const NamedVariable& arg)
{
        if (!IsBorrowingContainerElementSink(functionName, params, paramIndex, isMethod))
            return false;
        if (!IsProvenOwningNamedLocal(arg)) return false;

        LogErrorMessage(
            "call to '{}': '{}' still owns the object it was given, and frees it when it goes out "
            "of scope - but this container only BORROWS its elements and never frees them, so the "
            "stored element would dangle. Transfer the object with '{}', or declare the container's "
            "element '{}' so the container owns it.",
            { SpellFunctionSymbol(*this, functionName), arg.CallerName,
              std::format("{}({} {})", SpellFunctionSymbol(*this, functionName), "move", arg.CallerName),
              "unique T*" });
        return true;
    }

void LLVMBackend::RejectOwningLocalIntoBorrowingHelper(const std::string& functionName,
        const FunctionSymbol& callee, size_t paramIndex, const NamedVariable& arg)
{
        if (callee.Function == nullptr || paramIndex >= callee.Parameters.size()) return;
        if (callee.IsMethod && paramIndex == 0) return;
        if (!IsBarePointerParameter(callee.Parameters[paramIndex])
            || !IsProvenOwningNamedLocal(arg)) return;
        auto llvmIndex = CFlatParameterLLVMIndex(callee, (unsigned)paramIndex);
        if (!llvmIndex.has_value()) return;
        if (!FunctionBodyIsComplete(callee.Function))
        {
            owningLocalBorrowingHelperArgs_.push_back({
                callee.Function, *llvmIndex, functionName,
                callee.Parameters[paramIndex].VariableName, arg.CallerName,
                sourceFileName, currentLine, currentColumn, nullptr, nullptr, nullptr,
                !expectedError.empty() && expectedError != fileScopeExpectedError_
                    ? activeExpectScope_ : 0 });
            return;
        }
        const auto sinkSummary = BorrowingContainerSinkSummaryForParameter(
            callee.Function, *llvmIndex);
        if (sinkSummary.UnresolvedCallee)
        {
            owningLocalBorrowingHelperArgs_.push_back({
                callee.Function, *llvmIndex, functionName,
                callee.Parameters[paramIndex].VariableName, arg.CallerName,
                sourceFileName, currentLine, currentColumn, nullptr, nullptr, nullptr,
                !expectedError.empty() && expectedError != fileScopeExpectedError_
                    ? activeExpectScope_ : 0 });
            return;
        }
        if (!sinkSummary.ReachesSink())
        {
            if (sinkSummary.BudgetExhausted)
                ReportBorrowingHelperDepthLimit(SpellFunctionSymbol(*this, functionName),
                    callee.Parameters[paramIndex].VariableName, arg.CallerName);
            return;
        }
        LogErrorMessage(
            "call to '{}': '{}' still owns the object it was given, and the helper parameter '{}' "
            "stores it into a container that only BORROWS its elements and never frees them, so "
            "the stored element would dangle. Declare parameter '{}' as 'move' and call '{}(move "
            "{})', or declare the container's element 'unique T*'.",
            { SpellFunctionSymbol(*this, functionName), arg.CallerName,
              callee.Parameters[paramIndex].VariableName, callee.Parameters[paramIndex].VariableName,
              SpellFunctionSymbol(*this, functionName), arg.CallerName });
    }

void LLVMBackend::MarkVariableMoved(const std::string& name, bool pointeeMove)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                if (StdFunctionClosureSignature(it->second.TypeAndValue.TypeName) != nullptr)
                {
                    if (!it->second.ExplicitlyMovedNull)
                        ResetMovedStdFunctionSource(it->second.TypeAndValue.TypeName,
                                                    it->second.Storage, name);
                    return;
                }
                RecordMoveKill(name);
                it->second.IsMoved = true;
                it->second.PointeeMove = pointeeMove;
                it->second.PointeeMoveBlock = pointeeMove && builder
                    ? builder->GetInsertBlock() : nullptr;
                if (pointeeMove) RecordNullSet(name, true);
                return;
            }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
            {
                if (StdFunctionClosureSignature(it->second.TypeAndValue.TypeName) != nullptr)
                {
                    if (!it->second.ExplicitlyMovedNull)
                        ResetMovedStdFunctionSource(it->second.TypeAndValue.TypeName,
                                                    it->second.Storage, name);
                    return;
                }
                RecordMoveKill(name);
                it->second.IsMoved = true;
                it->second.PointeeMove = pointeeMove;
                it->second.PointeeMoveBlock = pointeeMove && builder
                    ? builder->GetInsertBlock() : nullptr;
                if (pointeeMove) RecordNullSet(name, true);
                return;
            }
        }
        RecordMoveKill(name);
    }

void LLVMBackend::MarkVariableMovedIntoInterface(const std::string& name)
{
        if (name.empty()) return;
        RecordMoveKill(name);
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                { it->second.MovedIntoInterface = true; return; }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
                { it->second.MovedIntoInterface = true; return; }
        }
    }

void LLVMBackend::SetViewOfFixedArrayStorage(const std::string& name, bool value, const std::string& sourceName)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                it->second.ViewOfFixedArrayStorage = value;
                it->second.ViewOfFixedArraySourceName = value ? sourceName : std::string();
                return;
            }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
            {
                it->second.ViewOfFixedArrayStorage = value;
                it->second.ViewOfFixedArraySourceName = value ? sourceName : std::string();
                return;
            }
        }
        auto global = globalNamedVariable.find(name);
        if (global != globalNamedVariable.end())
        {
            if (globalArrayViewNonInitializerStores_.contains(name)) value = false;
            if (value)
                global->second->setMetadata("cflat.array-view.fixed",
                    llvm::MDNode::get(*context, llvm::MDString::get(*context, sourceName)));
            else
                global->second->setMetadata("cflat.array-view.fixed", nullptr);
        }
    }

void LLVMBackend::SetRawArrayLengthKnown(const std::string& name, bool known)
{
        if (name.empty()) return;
        if (auto* binding = FindStackBindingByName(name))
        {
            if (binding->Storage != nullptr)
                rawArrayLengthStates_[binding->Storage].Known = known;
            return;
        }
        auto global = globalNamedVariable.find(name);
        if (global != globalNamedVariable.end())
        {
            if (globalArrayViewUnknownLengthStores_.contains(name)) known = false;
            global->second->setMetadata("cflat.array-view.length-known",
                llvm::MDNode::get(*context, llvm::MDString::get(*context, known ? "1" : "0")));
        }
    }

void LLVMBackend::SetRawArrayLengthState(const std::string& name, bool known, bool available,
        const std::vector<size_t>& sourceParams)
{
        if (name.empty()) return;
        if (auto* binding = FindStackBindingByName(name))
        {
            SetRawArrayLengthStateForStorage(binding->Storage,
                RawArrayLengthState{ known, available, sourceParams });
            return;
        }
        SetRawArrayLengthKnown(name, known);
    }

void LLVMBackend::SetRawArrayLengthStateForStorage(const llvm::Value* storage,
        const RawArrayLengthState& state)
{
        if (storage != nullptr)
        {
            RawArrayLengthState effective = state;
            if (staticArrayViewUnknownLengthStorages_.contains(storage))
            {
                effective.Known = false;
                effective.Available = false;
                effective.SourceParams.clear();
            }
            rawArrayLengthStates_[storage] = std::move(effective);
        }
    }

LLVMBackend::NamedVariable* LLVMBackend::FindStackBindingByName(const std::string& name)
{
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                return &it->second;
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
                return &it->second;
        }
        return nullptr;
    }

void LLVMBackend::SetGlobalArrayViewNonInitializerStores(std::unordered_set<std::string> names)
{
        globalArrayViewNonInitializerStores_.insert(names.begin(), names.end());
    }

void LLVMBackend::SetGlobalArrayViewUnknownLengthStores(std::unordered_set<std::string> names)
{
        globalArrayViewUnknownLengthStores_.insert(names.begin(), names.end());
    }

bool LLVMBackend::HasGlobalArrayViewStoreScan(const void* translationUnit) const
{
        return globalArrayViewStoreScans_.contains(std::format("{}#{}",
            reinterpret_cast<std::uintptr_t>(translationUnit), currentNamespace_));
}

void LLVMBackend::MarkGlobalArrayViewStoreScan(const void* translationUnit)
{
        globalArrayViewStoreScans_.insert(std::format("{}#{}",
            reinterpret_cast<std::uintptr_t>(translationUnit), currentNamespace_));
}

void LLVMBackend::AddGlobalArrayViewKnownGlobalNames(std::unordered_set<std::string> names)
{
        globalArrayViewKnownGlobalNames_.insert(names.begin(), names.end());
}

const std::unordered_set<std::string>& LLVMBackend::GlobalArrayViewKnownGlobalNames() const
{
        return globalArrayViewKnownGlobalNames_;
}

void LLVMBackend::AddGlobalArrayViewStoreEdges(
    std::vector<std::pair<std::string, std::string>> globalEdges,
    std::vector<std::pair<std::string, std::string>> staticEdges)
{
        globalArrayViewStoreEdges_.insert(globalArrayViewStoreEdges_.end(),
            std::make_move_iterator(globalEdges.begin()), std::make_move_iterator(globalEdges.end()));
        staticArrayViewGlobalStoreEdges_.insert(staticArrayViewGlobalStoreEdges_.end(),
            std::make_move_iterator(staticEdges.begin()), std::make_move_iterator(staticEdges.end()));
}

void LLVMBackend::FinalizeGlobalArrayViewStoreEdges()
{
        bool changed = true;
        while (changed)
        {
            changed = false;
            for (const auto& [target, source] : globalArrayViewStoreEdges_)
                if (globalArrayViewUnknownLengthStores_.contains(source)
                    || globalArrayViewUnknownLengthStores_.contains(ResolveQualifiedName(source)))
                    changed = globalArrayViewUnknownLengthStores_.insert(target).second || changed;
            for (const auto& [declarator, source] : staticArrayViewGlobalStoreEdges_)
                if (globalArrayViewUnknownLengthStores_.contains(source)
                    || globalArrayViewUnknownLengthStores_.contains(ResolveQualifiedName(source)))
                    changed = staticArrayViewUnknownLengthStoreDeclarators_.insert(declarator).second
                        || changed;
        }
}

std::string LLVMBackend::StaticArrayViewDeclaratorKey(const antlr4::Token* token) const
{
        if (token == nullptr) return {};
        auto* tokenSource = token->getTokenSource();
        const std::string source = tokenSource != nullptr
            ? tokenSource->getSourceName()
            : (currentSourceFilePath_.empty() ? sourceFileName : currentSourceFilePath_);
        return std::format("{}:{}:{}", source, token->getLine(),
            token->getCharPositionInLine());
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::SetStaticArrayViewUnknownLengthStoreDeclarators(
        std::unordered_set<std::string> declarators)
{
        staticArrayViewUnknownLengthStoreDeclarators_.insert(
            declarators.begin(), declarators.end());
    }

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::StaticArrayViewHasUnknownLengthStore(
        const std::string& declaratorKey) const
{
        return !declaratorKey.empty()
            && staticArrayViewUnknownLengthStoreDeclarators_.contains(declaratorKey);
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::MarkStaticArrayViewLengthUnknownForStorage(
        const llvm::Value* storage)
{
        if (storage == nullptr) return;
        staticArrayViewUnknownLengthStorages_.insert(storage);
        SetRawArrayLengthStateForStorage(storage, RawArrayLengthState{ false, false, {} });
}

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::SetStaticArrayViewUnknownLengthFieldStorePaths(
        std::unordered_map<std::string, std::unordered_set<std::string>> paths)
{
        for (auto& [declarator, fields] : paths)
        {
            auto& stored = staticArrayViewUnknownLengthFieldStorePaths_[declarator];
            stored.insert(fields.begin(), fields.end());
        }
    }

LLVM_ATTRIBUTE_NOINLINE const std::unordered_set<std::string>*
LLVMBackend::StaticArrayViewUnknownLengthFieldStorePaths(const std::string& declaratorKey) const
{
        auto it = staticArrayViewUnknownLengthFieldStorePaths_.find(declaratorKey);
        return it == staticArrayViewUnknownLengthFieldStorePaths_.end() ? nullptr : &it->second;
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::ApplyStaticArrayViewFieldUnknownLengthStores(
        const std::string& declaratorKey, const std::string& rootName)
{
        if (declaratorKey.empty() || rootName.empty()) return;
        const auto* paths = StaticArrayViewUnknownLengthFieldStorePaths(declaratorKey);
        if (paths == nullptr) return;
        for (const std::string& path : *paths)
        {
            NamedVariable field;
            field.TypeAndValue.IsArrayView = true;
            field.FieldPathRoot = rootName;
            field.FieldPathText = rootName + "." + path;
            MarkArrayViewFieldLengthUnknownDueToStore(field);
        }
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::SetGlobalArrayViewUnknownLengthFieldStorePaths(
        const std::unordered_map<std::string, std::unordered_set<std::string>>& paths)
{
        for (const auto& [rootName, fields] : paths)
        {
            auto& stored = globalArrayViewUnknownLengthFieldStorePaths_[rootName];
            stored.insert(fields.begin(), fields.end());
            if (globalNamedVariable.contains(rootName))
                ApplyGlobalArrayViewFieldUnknownLengthStores(rootName);
        }
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::ApplyGlobalArrayViewFieldUnknownLengthStores(
        const std::string& rootName)
{
        auto it = globalArrayViewUnknownLengthFieldStorePaths_.find(rootName);
        if (it == globalArrayViewUnknownLengthFieldStorePaths_.end()) return;
        for (const std::string& path : it->second)
        {
            NamedVariable field;
            field.TypeAndValue.IsArrayView = true;
            field.FieldPathRoot = rootName;
            field.FieldPathText = rootName + "." + path;
            MarkArrayViewFieldLengthUnknownDueToStore(field);
        }
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::MarkArrayViewFieldLengthUnknownDueToStore(
        const NamedVariable& namedVar)
{
        if (!HasArrayViewFieldLengthKey(namedVar)) return;
        llvm::Value* rootStorage = nullptr;
        const std::string key = ArrayViewFieldLengthKeyOf(namedVar, rootStorage);
        if (key.empty()) return;
        arrayViewFieldUnknownLengthStores_.insert(key);
        if (auto it = arrayViewFieldLengths_.find(key); it != arrayViewFieldLengths_.end())
            it->second.Known = false;
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::RequirePersistentArrayViewStoreCount(
        const NamedVariable& destination, const std::vector<size_t>& sourceParams)
{
        if (!destination.TypeAndValue.IsArrayView) return;
        bool persistent = llvm::isa_and_nonnull<llvm::GlobalVariable>(destination.Storage);
        if (!persistent && HasArrayViewFieldLengthKey(destination))
        {
            llvm::Value* rootStorage = nullptr;
            ArrayViewFieldLengthKeyOf(destination, rootStorage);
            persistent = llvm::isa_and_nonnull<llvm::GlobalVariable>(rootStorage);
            if (!persistent)
                if (const auto* root = FindStackVariableByStorage(rootStorage);
                    root != nullptr && root->IsStaticLocal)
                    persistent = true;
        }
        if (!persistent) return;
        for (size_t index : sourceParams)
            RequireCurrentFunctionArrayViewCountParameter(index);
    }

void LLVMBackend::RequireArrayViewCountParameter(const std::string& uniqueName, size_t index)
{
        if (uniqueName.empty()) return;
        arrayViewCountParamRequirements_[uniqueName].insert(index);
    }

void LLVMBackend::RequireCurrentFunctionArrayViewCountParameter(size_t index)
{
        if (currentFunction == nullptr) return;
        for (const auto& [_, overloads] : functionTable)
            for (const auto& symbol : overloads)
                if (symbol.Function == currentFunction && index < symbol.Parameters.size())
                {
                    RequireArrayViewCountParameter(symbol.UniqueName, index);
                    return;
                }
    }

void LLVMBackend::MarkCurrentFunctionArrayViewCountParameter(const NamedVariable& parameter)
{
        if (currentFunction == nullptr || parameter.TypeAndValue.VariableName.empty()) return;
        for (const auto& [_, overloads] : functionTable)
            for (const auto& symbol : overloads)
            {
                if (symbol.Function != currentFunction) continue;
                for (size_t i = 0; i < symbol.Parameters.size(); ++i)
                    if (symbol.Parameters[i].VariableName == parameter.TypeAndValue.VariableName)
                    {
                        RequireArrayViewCountParameter(symbol.UniqueName, i);
                        return;
                    }
            }
    }

/*
 * Refuses an array-view argument of unknown length when the callee reads that parameter's count.
 * Shared by the direct-call door and the interface-dispatch door, so both spell it identically.
 */
void LLVMBackend::RequireKnownArrayViewCount(const NamedVariable& arg, const std::string& parameterName,
        const std::string& shownFunctionName, const void* receiverCallSite)
{
    const RawArrayLengthState argState = RawArrayLengthStateOf(arg);
    bool countKnown = argState.Known
        || (arg.TypeAndValue.ConstArraySize > 0
            && !arg.TypeAndValue.IsArrayView);
    bool countAvailable = argState.Available;
    bool trustedGlobalCount = false;
    std::vector<size_t> sourceParams = argState.SourceParams;
    if (const auto* raw = FindRawArrayResult(arg.Primary); raw != nullptr)
    {
        countKnown = countKnown || raw->CountKnown;
        countAvailable = countAvailable || raw->Count != nullptr;
        for (size_t sourceIndex : raw->CountSourceParams)
            if (std::find(sourceParams.begin(), sourceParams.end(), sourceIndex)
                == sourceParams.end())
                sourceParams.push_back(sourceIndex);
    }
    if (!arg.FieldPathText.empty())
    {
        NamedVariable field = arg;
        AttachArrayViewFieldLengthStorage(field);
        const RawArrayLengthState fieldState = RawArrayLengthStateOf(field);
        countKnown = countKnown || fieldState.Known;
        countAvailable = countAvailable || fieldState.Available;
    }
    const NamedVariable* source = arg.Storage != nullptr
        ? FindVariableByStorage(arg.Storage) : nullptr;
    const std::string sourceName = !arg.CallerName.empty()
        ? arg.CallerName : arg.TypeAndValue.VariableName;
    if (source == nullptr && !sourceName.empty())
        source = FindLiveNamedVariable(sourceName);
    if (source != nullptr && source->TypeAndValue.IsArrayView)
    {
        const RawArrayLengthState sourceState = RawArrayLengthStateOf(*source);
        countKnown = countKnown || sourceState.Known;
        countAvailable = countAvailable || sourceState.Available;
        for (size_t sourceIndex : sourceState.SourceParams)
            if (std::find(sourceParams.begin(), sourceParams.end(), sourceIndex)
                == sourceParams.end())
                sourceParams.push_back(sourceIndex);
    }
    if (source == nullptr || !source->TypeAndValue.IsArrayView)
    {
        std::string globalName = sourceName;
        NamedVariable global = globalName.empty()
            ? NamedVariable{} : GetGlobalVariableNV(globalName);
        if (global.Storage == nullptr && arg.Storage != nullptr)
            for (const auto& [name, storage] : globalNamedVariable)
                if (storage == arg.Storage)
                {
                    globalName = name;
                    global = GetGlobalVariableNV(name);
                    break;
                }
        if (global.TypeAndValue.IsArrayView)
        {
            const RawArrayLengthState globalState = RawArrayLengthStateOf(global);
            countKnown = countKnown || globalState.Known;
            countAvailable = countAvailable || globalState.Available;
            trustedGlobalCount = globalState.Available
                && !globalArrayViewUnknownLengthStores_.contains(globalName);
            for (size_t sourceIndex : globalState.SourceParams)
                if (std::find(sourceParams.begin(), sourceParams.end(), sourceIndex)
                    == sourceParams.end())
                    sourceParams.push_back(sourceIndex);
        }
    }
    if (countKnown || trustedGlobalCount) return;
    if (countAvailable && !sourceParams.empty())
    {
        for (size_t sourceIndex : sourceParams)
            RequireCurrentFunctionArrayViewCountParameter(sourceIndex);
        return;
    }
    const std::string message = std::format(
        "cannot pass an array view with unknown length to parameter '{}' of '{}'",
        parameterName, shownFunctionName);
    if (receiverCallSite != nullptr)
    {
        auto* site = static_cast<const antlr4::tree::TerminalNode*>(receiverCallSite);
        SetSourceLocation(site->getSymbol()->getLine(),
                          site->getSymbol()->getCharPositionInLine());
    }
    LogError(message);
}

/*
 * A call through a function value has no known callee: any function bindable to the value's type
 * that reads view parameter 'index' of its count makes an unknown-length argument there unsafe.
 */
bool LLVMBackend::FuncPtrTypeRequiresArrayViewCount(const TypeAndValue& funcPtrType,
        size_t index) const
{
        for (const auto& [name, overloads] : functionTable)
            for (const auto& symbol : overloads)
            {
                // Free functions only: a method's requirement index counts 'this'.
                const auto* required = ArrayViewCountParameters(symbol.UniqueName);
                if (required == nullptr || !required->contains(index)) continue;
                if (DescribeFuncPtrBindMismatch(name, FuncPtrSigOfSymbol(symbol), funcPtrType).empty())
                    return true;
            }
        return false;
}

void LLVMBackend::RequireKnownFuncPtrViewArguments(const TypeAndValue& funcPtrType,
        const std::vector<NamedVariable>& argNVs)
{
        for (size_t i = 0; i < funcPtrType.FuncPtrParams.size() && i < argNVs.size(); ++i)
            if (funcPtrType.FuncPtrParams[i].IsArrayView
                && FuncPtrTypeRequiresArrayViewCount(funcPtrType, i))
                RequireKnownArrayViewCount(argNVs[i], std::to_string(i + 1), "a function value",
                                           nullptr);
}

/*
 * An interface method has no body, so its count requirement is the union over the implementors
 * the vtable slot may dispatch to. Index 0 of an implementor's parameters is 'this'.
 */
bool LLVMBackend::InterfaceImplRequiresArrayViewCount(const std::string& ifaceName,
        const InterfaceMethod& method, size_t index) const
{
        std::vector<std::string> implementors;
        // No proof of the implementor set is no proof that none reads the count: refuse.
        if (!EnumerateInterfaceImplementors(ifaceName, implementors, true)) return true;
        for (const auto& structName : implementors)
        {
            const llvm::Function* impl = LookupInterfaceMethodImpl(structName, method);
            if (impl == nullptr) continue;
            for (const auto& [_, overloads] : functionTable)
                for (const auto& symbol : overloads)
                    if (symbol.Function == impl)
                        if (const auto* required = ArrayViewCountParameters(symbol.UniqueName);
                            required != nullptr && required->contains(index + 1))
                            return true;
        }
        return false;
}

const std::unordered_set<size_t>* LLVMBackend::ArrayViewCountParameters(
        const std::string& uniqueName) const
{
        auto it = arrayViewCountParamRequirements_.find(uniqueName);
        return it == arrayViewCountParamRequirements_.end() ? nullptr : &it->second;
    }

bool LLVMBackend::HasArrayViewFieldLengthKey(const NamedVariable& namedVar) const
{
        // A view LOCAL copied from a field keeps the field path for provenance, but its own alloca holds
        // its own count; only a field access (address computed into the struct) uses the field's slot.
        return namedVar.TypeAndValue.IsArrayView && !namedVar.FieldPathText.empty()
            && !llvm::isa_and_nonnull<llvm::AllocaInst>(namedVar.Storage);
    }

std::string LLVMBackend::ArrayViewFieldLengthKeyOf(const NamedVariable& namedVar,
        llvm::Value*& rootStorage) const
{
        rootStorage = nullptr;
        if (!namedVar.FieldPathRoot.empty())
        {
            rootStorage = FindVariableStorage(namedVar.FieldPathRoot).Storage;
            if (rootStorage == nullptr)
                rootStorage = GetGlobalVariableNV(namedVar.FieldPathRoot).Storage;
        }
        const void* rootIdentity = rootStorage != nullptr
            ? static_cast<const void*>(rootStorage)
            : currentFunction != nullptr
                ? static_cast<const void*>(currentFunction)
                : static_cast<const void*>(module.get());
        return std::to_string(reinterpret_cast<std::uintptr_t>(rootIdentity))
            + "|" + namedVar.FieldPathText;
    }

bool LLVMBackend::ArrayViewFieldReusableKnown(const NamedVariable& namedVar, llvm::Value* rootStorage)
{
        bool reusableKnown = !namedVar.MovePathHasDynamicIndex;
        if (auto* globalRoot = llvm::dyn_cast_or_null<llvm::GlobalVariable>(rootStorage))
            reusableKnown = reusableKnown && !namedVar.FieldPathThroughPointer
                && !namedVar.FieldPathHasPointerDereference
                && !escapedGlobalArrayViewRoots_.contains(globalRoot);
        else if (rootStorage != nullptr && llvm::isa<llvm::AllocaInst>(rootStorage))
        {
            auto* localRoot = FindStackVariableByStorage(rootStorage);
            const bool namedPointerRoot = localRoot != nullptr
                && localRoot->TypeAndValue.Pointer && !localRoot->TypeAndValue.ElemPointer
                && !arrayViewFieldRootAliased_.contains(rootStorage)
                && FindStackArgumentByStorage(rootStorage) == nullptr;
            const bool pointerPathSafe = (!namedVar.FieldPathThroughPointer
                && !namedVar.FieldPathHasPointerDereference) || namedPointerRoot;
            reusableKnown = reusableKnown && localRoot != nullptr
                && !localRoot->AddressEscaped && pointerPathSafe;
        }
        else
            reusableKnown = false;
        return reusableKnown;
    }

LLVMBackend::RawArrayLengthState LLVMBackend::RawArrayLengthStateOf(const NamedVariable& namedVar)
{
        // A raw array result carries its own count facts (the expression-result path).
        if (const auto* raw = FindRawArrayResult(namedVar.Primary); raw != nullptr)
            return RawArrayLengthState{ raw->CountKnown, raw->Count != nullptr,
                raw->CountSourceParams };
        if (HasArrayViewFieldLengthKey(namedVar))
        {
            llvm::Value* rootStorage = nullptr;
            const std::string key = ArrayViewFieldLengthKeyOf(namedVar, rootStorage);
            bool known = false;
            if (auto it = arrayViewFieldLengths_.find(key); it != arrayViewFieldLengths_.end())
                known = it->second.Known && ArrayViewFieldReusableKnown(namedVar, rootStorage);
            return RawArrayLengthState{ known, true, {} };
        }
        if (namedVar.Storage == nullptr) return {};
        // Globals keep their facts as metadata on the GlobalVariable, unless a stack binding owns it (static local).
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(namedVar.Storage);
            global != nullptr && FindStackVariableByStorage(global) == nullptr
            && FindStackArgumentByStorage(global) == nullptr)
        {
            RawArrayLengthState state;
            if (auto* length = global->getMetadata("cflat.array-view.length");
                length != nullptr && length->getNumOperands() == 1)
                if (llvm::dyn_cast<llvm::ValueAsMetadata>(length->getOperand(0)) != nullptr)
                    state.Available = true;
            if (auto* known = global->getMetadata("cflat.array-view.length-known");
                known != nullptr && known->getNumOperands() == 1)
                if (auto* value = llvm::dyn_cast<llvm::MDString>(known->getOperand(0));
                    value != nullptr)
                    state.Known = value->getString() == "1";
            return state;
        }
        if (auto it = rawArrayLengthStates_.find(namedVar.Storage); it != rawArrayLengthStates_.end())
            return it->second;
        return {};
    }

void LLVMBackend::AttachArrayViewFieldLengthStorage(NamedVariable& namedVar)
{
        if (!HasArrayViewFieldLengthKey(namedVar)) return;
        llvm::Value* rootStorage = nullptr;
        const std::string key = ArrayViewFieldLengthKeyOf(namedVar, rootStorage);
        auto [it, inserted] = arrayViewFieldLengths_.try_emplace(key);
        if (inserted)
        {
            auto* i64Ty = builder->getInt64Ty();
            if (llvm::isa_and_nonnull<llvm::GlobalVariable>(rootStorage))
            {
                it->second.Storage = new llvm::GlobalVariable(*module, i64Ty, false,
                    llvm::GlobalValue::InternalLinkage, builder->getInt64(-1),
                    "__cflat_array_view_field_length");
            }
            else
            {
                it->second.Storage = AllocaAtEntry(i64Ty, nullptr, "array_view_field_length");
                builder->CreateStore(builder->getInt64(-1), it->second.Storage);
            }
        }
        if (!ArrayViewFieldReusableKnown(namedVar, rootStorage)) it->second.Known = false;
        namedVar.RawArrayLengthStorage = it->second.Storage;
    }

LLVM_ATTRIBUTE_NOINLINE void LLVMBackend::SetArrayViewFieldLengthKnown(
        const NamedVariable& namedVar, bool known)
{
        if (!HasArrayViewFieldLengthKey(namedVar)) return;
        llvm::Value* rootStorage = nullptr;
        const std::string key = ArrayViewFieldLengthKeyOf(namedVar, rootStorage);
        if (auto it = arrayViewFieldLengths_.find(key); it != arrayViewFieldLengths_.end())
            it->second.Known = known && !arrayViewFieldUnknownLengthStores_.contains(key);
    }

void LLVMBackend::SetInterfaceBoxIsBorrowed(const std::string& name, bool borrowed,
                                   const std::string& sourceName)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            if (!borrowed)
            {
                nv->InterfaceBoxProvenanceUnknown = true;
                nv->BorrowedInterfaceBox = false;
                nv->BorrowedInterfaceBoxSource.clear();
                nv->BorrowedInterfaceBoxSlots.clear();
                return;
            }
            if (nv->InterfaceBoxProvenanceUnknown) return;
            nv->BorrowedInterfaceBox = true;
            nv->BorrowedInterfaceBoxSource = sourceName;
            return;
        }
    }

void LLVMBackend::SetInterfaceBoxBorrowSlots(const std::string& name,
                                              const std::vector<llvm::Value*>& slots)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            nv->BorrowedInterfaceBoxSlots = slots;
            return;
        }
    }

void LLVMBackend::MarkPointerRebound(const std::string& name, const std::string& inheritedOwner,
                            bool coalesceJoin, bool reboundToOwnedValue)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            nv->PointerRebound = true;
            if (!ownFlagLoopReownSnapshots_.empty() && nv->Storage != nullptr
                && nv->TypeAndValue.Pointer && !nv->TypeAndValue.IsArrayView
                && !nv->TypeAndValue.IsFunctionPointer && nv->FieldName.empty()
                && llvm::isa<llvm::AllocaInst>(nv->Storage))
                loopIterationAssigned_.insert(nv->Storage);
            // Recorded, not consulted, here: a retiring consumer must also prove the store was
            // reached (same basic block), which is why the block travels with the bit.
            nv->ReboundToOwnedValue = reboundToOwnedValue;
            nv->ReboundBlock = reboundToOwnedValue ? builder->GetInsertBlock() : nullptr;
            nv->ReboundFunction = nv->ReboundBlock != nullptr ? nv->ReboundBlock->getParent() : nullptr;
            nv->InheritedKeepsOwner = !inheritedOwner.empty();
            nv->InheritedKeepsOwnerSource = inheritedOwner;
            nv->CoalesceRebound = coalesceJoin;
            // Written unconditionally so a plain '=' retires whatever join a declaration (or an
            // earlier store) recorded; SetJoinKeepsOwner re-arms it when THIS RHS is such a join.
            nv->JoinKeepsOwner = false;
            nv->JoinKeepsOwnerSource.clear();
            nv->JoinKeepsOwnerSlots.clear();
            return;
        }
    }

void LLVMBackend::SetJoinKeepsOwner(const std::string& name, const std::string& owner,
                           const std::vector<llvm::Value*>& slots)
{
        if (name.empty() || owner.empty() || slots.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            nv->JoinKeepsOwner = true;
            nv->JoinKeepsOwnerSource = owner;
            nv->JoinKeepsOwnerSlots = slots;
            return;
        }
    }

void LLVMBackend::RecordAssignBorrow(const std::string& name, const std::string& origin,
                           const std::string& uniqueField, bool throughField, bool keepExistingOrigin,
                           bool uniqueFieldViaCall)
{
        if (name.empty() || origin.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            // A '??=' keeps the OLD referent when its arm is not taken, so an owner it may not
            // overwrite stays an owner, and so does the origin an existing borrow names.
            if (keepExistingOrigin && (nv->IsOwning || nv->IsNewAllocated)) return;
            if (keepExistingOrigin && nv->IsBorrowed && !nv->BorrowedOrigin.empty()) return;
            // A plain '=' to a borrow gives up the compile-time owner bit, or a later `owner = raw`
            // adopts the borrowed pointee (T207). The runtime OwnFlag is what frees the object at
            // scope exit, so it must survive the borrow: EmitOwnedPtrRelease at the store releases
            // the old block and clears the flag. A move parameter has no flag yet, so it gets one
            // (true from entry) here, before that release reads it.
            if (nv->IsOwning || nv->IsNewAllocated)
            {
                nv->BorrowSuppressedOwner = true;
                if (nv->IsOwning && !nv->OwnFlagActive && nv->OwnFlag == nullptr
                    && IsFunctionParameterStorage(nv->Storage))
                    ActivateParamOwnFlag(*nv);
            }
            nv->IsOwning = false;
            nv->IsNewAllocated = false;
            nv->BorrowsOwningLocal = false;
            nv->OwningLocalOrigin.clear();
            nv->OwningLocalStorage = nullptr;
            nv->OwningLocalBorrowAfterRebind = false;
            nv->IsBorrowed = true;
            nv->BorrowedOrigin = origin;
            nv->BorrowedUniqueField = uniqueField;
            nv->BorrowedUniqueFieldViaCall = uniqueFieldViaCall;
            nv->BorrowedThroughField = throughField;
            nv->AssignBorrowBlock = builder->GetInsertBlock();
            if (nv->Storage != nullptr)
                assignBorrowLoopDepth_[nv->Storage] = ownFlagLoopReownSnapshots_.size();
            return;
        }
    }

void LLVMBackend::RecordAssignOwningLocalBorrow(const std::string& name,
                                       const std::string& origin,
                                       llvm::Value* ownerStorage)
{
        if (name.empty() || origin.empty() || ownerStorage == nullptr) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            if (nv->IsOwning || nv->IsNewAllocated) return;
            nv->IsBorrowed = false;
            nv->BorrowedOrigin.clear();
            nv->BorrowedUniqueField.clear();
            nv->BorrowedUniqueFieldViaCall = false;
            nv->BorrowedThroughField = false;
            nv->BorrowsOwningLocal = true;
            nv->OwningLocalOrigin = origin;
            nv->OwningLocalStorage = ownerStorage;
            const auto* owner = FindVariableByStorage(ownerStorage);
            nv->OwningLocalBorrowAfterRebind = owner != nullptr && owner->PointerRebound;
            nv->AssignBorrowBlock = builder->GetInsertBlock();
            return;
        }
    }

void LLVMBackend::SetPointsToBorrowedByValueParam(const std::string& name, bool value)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            nv->PointsToBorrowedByValueParam = value;
            return;
        }
    }

LLVMBackend::NamedVariable* LLVMBackend::FindInnermostNamedVariable(const std::string& name)
{
        if (name.empty()) return nullptr;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                return &it->second;
            if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                return &it2->second;
        }
        return nullptr;
    }

void LLVMBackend::SetPointsToBorrowedAddress(const std::string& name, bool value, bool mayValue)
{
        NamedVariable* nv = FindInnermostNamedVariable(name);
        if (nv == nullptr) return;
        nv->PointsToBorrowedAddress = value;
        nv->MayPointToBorrowedAddress = value || mayValue;
        nv->BorrowedAddressFields.clear();
    }

void LLVMBackend::SetFieldBorrowedAddress(const std::string& name, const std::string& path, bool value)
{
        NamedVariable* nv = FindInnermostNamedVariable(name);
        if (nv == nullptr) return;
        if (path.empty())
        {
            // Escaped member arrays stay escaped: their aliases outlive any store to the root.
            std::erase_if(nv->BorrowedAddressFields,
                [](const std::string& known) { return !known.ends_with("[!"); });
            return;
        }
        // A store to `a` retires the facts below it (`a.p`, `a[0]`, `a[0]#`) along with `a` itself.
        std::erase_if(nv->BorrowedAddressFields, [&](const std::string& known) {
            return known == path || (known.size() > path.size()
                && known.compare(0, path.size(), path) == 0
                && (known[path.size()] == '.' || known[path.size()] == '['
                    || known[path.size()] == '#')
                && !known.ends_with("[!"));
        });
        if (nv->FieldFactsEscaped || !SlotPathTrackedOn(*nv, path) || SlotPathEscaped(*nv, path))
            return;
        if (value)
            nv->BorrowedAddressFields.insert(path);
        else if (SlotPathUnderDynamicMarker(*nv, path))
            nv->BorrowedAddressFields.insert(path + "#");
    }

bool LLVMBackend::SlotPathEscaped(const NamedVariable& root, const std::string& path)
{
        for (size_t open = path.find('['); open != std::string::npos; open = path.find('[', open + 1))
            if (root.BorrowedAddressFields.contains(path.substr(0, open) + "[!")) return true;
        return false;
    }

bool LLVMBackend::SlotPathUnderDynamicMarker(const NamedVariable& root, const std::string& path)
{
        // `prefix[*` covers `path` unless a later static store (`path#` or an ancestor's) owns it.
        bool covered = false;
        for (size_t open = path.find('['); open != std::string::npos; open = path.find('[', open + 1))
        {
            if (!root.BorrowedAddressFields.contains(path.substr(0, open) + "[*")) continue;
            covered = true;
            const size_t close = path.find(']', open);
            if (close == std::string::npos) return true;
            for (size_t cut = path.find_first_of(".[", close + 1); ;
                 cut = path.find_first_of(".[", cut + 1))
            {
                if (root.BorrowedAddressFields.contains(path.substr(0, cut) + "#"))
                {
                    covered = false;
                    break;
                }
                if (cut == std::string::npos) break;
            }
            if (covered) return true;
        }
        return false;
    }

void LLVMBackend::NoteDynamicSlotBorrow(const std::string& name, const NamedVariable& slot,
        const std::unordered_set<std::string>* structFacts)
{
        NamedVariable* nv = FindInnermostNamedVariable(name);
        if (nv == nullptr || nv->FieldFactsEscaped) return;
        // Known small extent: every element's slot, so a later static store retires its own.
        constexpr int kMaxExpandedExtent = 64;
        const int extent = slot.MovePathDynamicExtent;
        if (extent > 0 && extent <= kMaxExpandedExtent)
        {
            for (int k = 0; k < extent; ++k)
            {
                const std::string path = slot.MovePathDynamicPrefix + "[" + std::to_string(k) + "]"
                    + slot.MovePathDynamicSuffix;
                if (!SlotPathTrackedOn(*nv, path) || SlotPathEscaped(*nv, path)) continue;
                if (structFacts == nullptr)
                    nv->BorrowedAddressFields.insert(path);
                else
                    for (const std::string& below : *structFacts)
                        nv->BorrowedAddressFields.insert(
                            path + (below.front() == '[' ? "" : ".") + below);
            }
            return;
        }
        // Unknown extent: the marker `prefix[*` stands for every element under the array.
        const std::string under = slot.MovePathDynamicPrefix + "[";
        if (!SlotPathTrackedOn(*nv, under + "*") || SlotPathEscaped(*nv, under + "0]")) return;
        // The new store may hit an element a static store had proven owned: drop those overrides.
        std::erase_if(nv->BorrowedAddressFields, [&](const std::string& known) {
            return known.starts_with(under) && known.ends_with("#");
        });
        nv->BorrowedAddressFields.insert(under + "*");
    }

std::string LLVMBackend::BorrowSlotKey(const NamedVariable& nv)
{
        if (nv.MovePathHasDynamicIndex) return {};
        // FieldMoveKey keeps a member-array element (`h.arr[0]`) out of move tracking only.
        std::string key = FieldMoveKey(nv);
        if (key.empty() && nv.IsElementAccess) key = nv.MovePathKey;
        return key;
    }

bool LLVMBackend::SlotPathTrackedOn(const NamedVariable& root, const std::string& path)
{
        // `[K]` element facts only on a fixed-array alloca; a pointer root's slots have aliases.
        return path.empty() || path.front() != '['
            || (root.TypeAndValue.ConstArraySize > 0 && !root.TypeAndValue.IsArrayView
                && llvm::isa_and_nonnull<llvm::AllocaInst>(root.Storage));
    }

void LLVMBackend::MarkFieldFactsEscaped(const std::string& name)
{
        NamedVariable* nv = FindInnermostNamedVariable(name);
        if (nv == nullptr) return;
        nv->FieldFactsEscaped = true;
        nv->BorrowedAddressFields.clear();
    }

void LLVMBackend::NoteWholeArrayAliasRead(const NamedVariable& source)
{
        if (source.IsElementAccess || source.CallerName.empty()
            || source.TypeAndValue.ConstArraySize == 0)
            return;
        if (source.FieldName.empty())
        {
            MarkFieldFactsEscaped(source.CallerName);
            return;
        }
        // A member fixed array (`fill(h.arr)`): only its own elements escape (`arr[!`), never the
        // root's other slots (`h.p`).
        const std::string arrayPath = BorrowSlotKey(source);
        NamedVariable* nv = FindInnermostNamedVariable(source.CallerName);
        if (nv == nullptr || arrayPath.empty()) return;
        const std::string under = arrayPath + "[";
        std::erase_if(nv->BorrowedAddressFields,
            [&](const std::string& known) { return known.starts_with(under); });
        nv->BorrowedAddressFields.insert(under + "!");
    }

void LLVMBackend::CopyFieldBorrowedAddresses(const std::string& destination, const std::string& source)
{
        NamedVariable* dst = FindInnermostNamedVariable(destination);
        if (dst == nullptr) return;
        const NamedVariable* src = FindInnermostNamedVariable(source);
        if (src == dst) return;
        std::unordered_set<std::string> escaped;
        for (const std::string& known : dst->BorrowedAddressFields)
            if (known.ends_with("[!")) escaped.insert(known);
        if (src == nullptr || dst->FieldFactsEscaped)
            dst->BorrowedAddressFields.clear();
        else
            dst->BorrowedAddressFields = src->BorrowedAddressFields;
        dst->BorrowedAddressFields.insert(escaped.begin(), escaped.end());
    }

void LLVMBackend::MergeBorrowedAddressFields(std::unordered_set<std::string>& into,
        const std::unordered_set<std::string>& other)
{
        // Facts and markers join by union; an owned override (`[0]#`) only where both paths agree.
        std::erase_if(into, [&](const std::string& known) {
            return known.ends_with("#") && !other.contains(known);
        });
        for (const std::string& known : other)
            if (!known.ends_with("#")) into.insert(known);
    }

void LLVMBackend::CopyFieldBorrowedAddressesUnder(const std::string& destination,
        const std::string& prefix, const std::string& source)
{
        if (prefix.empty()) return;
        NamedVariable* dst = FindInnermostNamedVariable(destination);
        const NamedVariable* src = FindInnermostNamedVariable(source);
        if (dst == nullptr || src == nullptr || src == dst || dst->FieldFactsEscaped) return;
        for (const std::string& path : src->BorrowedAddressFields)
            dst->BorrowedAddressFields.insert(prefix + (path.front() == '[' ? "" : ".") + path);
    }

bool LLVMBackend::StoredValueMayBorrowAddress(const NamedVariable& value) const
{
        return IsBorrowedAddressValue(value.Primary) || IsProvableNonHeapAddressSource(value)
            || value.PointsToBorrowedAddress || value.MayPointToBorrowedAddress
            || CopyReadBorrowState(value).second || JoinHasBorrowedAddressArm(value.Primary);
    }

void LLVMBackend::NoteBraceSlotBorrow(const llvm::Value* destination, const std::string& path)
{
        if (destination != nullptr && !path.empty()) braceSlotBorrows_.emplace_back(destination, path);
    }

void LLVMBackend::NoteBraceNestedSlot(const llvm::Value* child, const llvm::Value* parent,
        const std::string& path)
{
        if (child != nullptr && parent != nullptr && child != parent && !path.empty())
            braceSlotParents_[child] = { parent, path };
    }

void LLVMBackend::ApplyBraceSlotBorrows(const std::string& name)
{
        const NamedVariable* nv = name.empty() ? nullptr : FindInnermostNamedVariable(name);
        const llvm::Value* root = nv != nullptr ? nv->Storage : nullptr;
        if (root != nullptr && llvm::isa<llvm::AllocaInst>(root))
            for (const auto& [destination, leaf] : braceSlotBorrows_)
            {
                // Walk the nested-destination links up to the binding's storage, building the path.
                std::string path = leaf;
                const llvm::Value* at = destination;
                for (size_t depth = 0; at != root && depth < 64; ++depth)
                {
                    auto it = braceSlotParents_.find(at);
                    if (it == braceSlotParents_.end()) { at = nullptr; break; }
                    path = it->second.second + (path.front() == '[' ? "" : ".") + path;
                    at = it->second.first;
                }
                if (at == root) SetFieldBorrowedAddress(name, path, true);
            }
    }

void LLVMBackend::ClearBraceSlotBorrows()
{
        braceSlotBorrows_.clear();
        braceSlotParents_.clear();
    }

void LLVMBackend::SetStackCharBufferBorrow(const std::string& name, bool value,
                                           const std::string& source, size_t scopeDepth)
{
        if (name.empty()) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            nv->StackCharBufferBorrow = value;
            nv->StackCharBufferSource = value ? source : std::string();
            nv->StackCharBufferScopeDepth = value ? scopeDepth : 0;
            return;
        }
}

bool LLVMBackend::RetireAssignBorrow(const std::string& name, llvm::BasicBlock* statementBlock)
{
        if (name.empty()) return false;
        // The statement block proves same-statement retirement; loop depth also allows a fresh
        // owning store after an inner-loop join, without crossing a possibly-zero-trip loop.
        llvm::BasicBlock* here = statementBlock != nullptr ? statementBlock : builder->GetInsertBlock();
        llvm::BasicBlock* continuation = builder->GetInsertBlock();
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            NamedVariable* nv = nullptr;
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                nv = &it->second;
            else if (auto it2 = frame.functionArgument.find(name); it2 != frame.functionArgument.end())
                nv = &it2->second;
            if (nv == nullptr) continue;
            auto borrowLoopDepth = assignBorrowLoopDepth_.find(nv->Storage);
            const bool nonMoveUniqueSink = std::ranges::any_of(
                ownFlagLoopReownSnapshots_, [&](const auto& loop) {
                    return std::ranges::any_of(loop.uniqueOwnerSinks, [&](const auto& sink) {
                        return sink.Storage == nv->Storage && sink.IsUnique && !sink.IsMove;
                    }) || std::ranges::any_of(loop.moveOwnerSinks, [&](const auto& sink) {
                        return sink.Storage == nv->Storage;
                    });
                });
            const bool sameLoopDepth = !nonMoveUniqueSink
                && borrowLoopDepth != assignBorrowLoopDepth_.end()
                && borrowLoopDepth->second != 0
                && borrowLoopDepth->second == ownFlagLoopReownSnapshots_.size()
                && !ownFlagLoopReownSnapshots_.back().borrowedContinueStorages.contains(nv->Storage);
            // An invoke or owning cleanup can retarget straight-line facts to this normal continuation.
            const bool sameStatement = nv->AssignBorrowBlock == here
                || (statementBlock != nullptr && nv->AssignBorrowBlock == continuation);
            if (nv->AssignBorrowBlock == nullptr
                || (!sameStatement && !sameLoopDepth))
                return false;
            nv->IsBorrowed = false;
            nv->BorrowedOrigin.clear();
            nv->BorrowedUniqueField.clear();
            nv->BorrowedUniqueFieldViaCall = false;
            nv->BorrowedThroughField = false;
            nv->BorrowsOwningLocal = false;
            nv->OwningLocalOrigin.clear();
            nv->OwningLocalStorage = nullptr;
            nv->OwningLocalBorrowAfterRebind = false;
            nv->AssignBorrowBlock = nullptr;
            assignBorrowLoopDepth_.erase(nv->Storage);
            return true;
        }
        return false;
    }

bool LLVMBackend::IsFunctionParameterStorage(const llvm::Value* slot) const
{
        if (slot == nullptr) return false;
        for (const auto& frame : stackNamedVariable)
            for (const auto& [varName, nv] : frame.functionArgument)
                if (nv.Storage == slot) return true;
        return false;
    }

void LLVMBackend::MarkVariableUnmoved(const std::string& name)
{
        if (name.empty()) return;
        RecordMoveGenRevive(name);
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                {
                    it->second.IsMoved = false;
                    it->second.PointeeMove = false;
                    it->second.PointeeMoveBlock = nullptr;
                    return;
                }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
                {
                    it->second.IsMoved = false;
                    it->second.PointeeMove = false;
                    it->second.PointeeMoveBlock = nullptr;
                    return;
                }
        }
    }

void LLVMBackend::MarkVariableExplicitlyMovedNull(const std::string& name, bool pointeeMove)
{
        if (name.empty() || !builder) return;
        llvm::BasicBlock* bb = builder->GetInsertBlock();
        if (!bb) return;
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                if (it->second.AddressEscaped) return;
                it->second.ExplicitlyMovedNull = true;
                it->second.ExplicitNullBlock = bb;
                it->second.PointeeMove = pointeeMove;
                it->second.PointeeMoveBlock = pointeeMove ? bb : nullptr;
                EnsureConditionalDropFlag(it->second);
                if (it->second.ConditionalDropFlag != nullptr)
                    builder->CreateStore(builder->getInt1(false), it->second.ConditionalDropFlag);
                RecordNullSet(name, pointeeMove);
                return;
            }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
            {
                if (it->second.AddressEscaped) return;
                it->second.ExplicitlyMovedNull = true;
                it->second.ExplicitNullBlock = bb;
                it->second.PointeeMove = pointeeMove;
                it->second.PointeeMoveBlock = pointeeMove ? bb : nullptr;
                EnsureConditionalDropFlag(it->second);
                if (it->second.ConditionalDropFlag != nullptr)
                    builder->CreateStore(builder->getInt1(false), it->second.ConditionalDropFlag);
                RecordNullSet(name, pointeeMove);
                return;
            }
        }
    }

void LLVMBackend::MarkVariableNotExplicitlyMovedNull(const std::string& name)
{
        if (name.empty()) return;
        RecordNullClear(name);
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                {
                    it->second.ExplicitlyMovedNull = false;
                    it->second.ExplicitNullBlock = nullptr;
                    it->second.PointeeMove = false;
                    it->second.PointeeMoveBlock = nullptr;
                    RearmConditionalDropFlag(it->second);
                    return;
                }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
                {
                    it->second.ExplicitlyMovedNull = false;
                    it->second.ExplicitNullBlock = nullptr;
                    it->second.PointeeMove = false;
                    it->second.PointeeMoveBlock = nullptr;
                    RearmConditionalDropFlag(it->second);
                    return;
                }
        }
    }

void LLVMBackend::MarkStorageNotExplicitlyMovedNull(llvm::Value* storage)
{
        if (storage == nullptr) return;
        // By-value parameters too: a `?:` arm `move a` of a parameter re-arms it like a local.
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            for (auto& entry : frame.namedVariable)
                if (entry.second.Storage == storage)
                {
                    MarkVariableNotExplicitlyMovedNull(entry.first);
                    return;
                }
            for (auto& entry : frame.functionArgument)
                if (entry.second.Storage == storage)
                {
                    MarkVariableNotExplicitlyMovedNull(entry.first);
                    return;
                }
        }
    }

void LLVMBackend::MarkVariableAddressEscaped(const std::string& name)
{
        if (name.empty()) return;
        RecordNullEscape(name);
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                it->second.AddressEscaped = true;
                it->second.ExplicitlyMovedNull = false;
                it->second.ExplicitNullBlock = nullptr;
                it->second.PointeeMove = false;
                it->second.PointeeMoveBlock = nullptr;
                return;
            }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
            {
                it->second.AddressEscaped = true;
                it->second.ExplicitlyMovedNull = false;
                it->second.ExplicitNullBlock = nullptr;
                it->second.PointeeMove = false;
                it->second.PointeeMoveBlock = nullptr;
                return;
            }
        }
        if (auto global = globalNamedVariable.find(name); global != globalNamedVariable.end())
            escapedGlobalArrayViewRoots_.insert(global->second);
    }

void LLVMBackend::MarkArrayViewFieldRootAliased(llvm::Value* storage)
{
        if (storage == nullptr) return;
        if (FindStackVariableByStorage(storage) != nullptr)
        {
            arrayViewFieldRootAliased_.insert(storage);
            return;
        }
        if (FindStackArgumentByStorage(storage) != nullptr)
        {
            arrayViewFieldRootAliased_.insert(storage);
            return;
        }
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(storage))
            escapedGlobalArrayViewRoots_.insert(global);
    }

bool LLVMBackend::IsExplicitlyMovedNullHere(const NamedVariable& nv) const
{
        return nv.ExplicitlyMovedNull && !nv.AddressEscaped && suppressExplicitNullDerefGuard_ == 0
            && builder && nv.ExplicitNullBlock == builder->GetInsertBlock();
    }

bool LLVMBackend::IsMovedDerefHere(const NamedVariable& nv) const
{
        return IsExplicitlyMovedNullHere(nv)
            || (nv.PointeeMove && !nv.AddressEscaped && suppressExplicitNullDerefGuard_ == 0
                && builder && nv.PointeeMoveBlock == builder->GetInsertBlock());
    }

std::string LLVMBackend::MovedDerefDiagnostic(const NamedVariable& nv) const
{
        if (nv.PointeeMove)
            return std::format("pointee of '{}' was moved", nv.CallerName);
        return std::format(
            "dereference of moved variable '{}' (it is null after the move)", nv.CallerName);
    }

std::string LLVMBackend::UniqueFieldNullKey(const NamedVariable& nv) const
{
        if (!(nv.TypeAndValue.IsUnique || IsCoreUniqueType(nv.TypeAndValue.TypeName))) return "";
        // A bare receiver field (`p` in a method) is `this->p`: indirect, keyed "this.p".
        if (nv.FieldName.empty() && nv.RootIsBorrowedThisField && !nv.ThisFieldPath.empty()
            && nv.CallerName.empty() && nv.FieldPathText.empty() && !nv.IsElementAccess)
        {
            const NamedVariable* receiver = nullptr;
            for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
                if (auto it = frame.functionArgument.find("this"); it != frame.functionArgument.end())
                {
                    receiver = &it->second;
                    break;
                }
            if (receiver == nullptr) return "";
            std::string key = "this." + nv.ThisFieldPath;
            indirectNullRoots_[key] = receiver->Storage;
            return key;
        }
        if (nv.FieldName.empty() || nv.FieldPathText.empty() || nv.FieldPathRoot.empty()) return "";
        // The null-state analysis keys by name: a root shadowing an outer same-named binding is unchecked.
        const NamedVariable* root = nullptr;
        bool rootIsParameter = false;
        auto findRoot = [&](const std::string& name) {
            for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
            {
                auto it = frame.namedVariable.find(name);
                auto arg = frame.functionArgument.find(name);
                if (it == frame.namedVariable.end() && arg == frame.functionArgument.end()) continue;
                if (root != nullptr) return false;
                rootIsParameter = it == frame.namedVariable.end();
                root = rootIsParameter ? &arg->second : &it->second;
            }
            return true;
        };
        if (!findRoot(nv.FieldPathRoot)) return "";
        // `this->p` is rooted at "this" but spelled through the receiver parameter ("T__.p").
        if (root == nullptr && !nv.FieldPathText.starts_with(nv.FieldPathRoot + "."))
            if (size_t dot = nv.FieldPathText.find('.'); dot != std::string::npos)
                if (!findRoot(nv.FieldPathText.substr(0, dot)) || (root != nullptr && !rootIsParameter))
                    return "";
        const llvm::Value* globalStorage = nullptr;
        if (root == nullptr)
            if (auto g = globalNamedVariable.find(nv.FieldPathRoot); g != globalNamedVariable.end())
                globalStorage = g->second;
        if (root == nullptr && globalStorage == nullptr) return "";
        const bool global = root == nullptr;
        std::string key;
        if (nv.IsElementAccess)
        {
            // A constant-index element path ("a[0].p"); a dynamic index is unchecked.
            if (nv.MovePathHasDynamicIndex || nv.MovePathKey.empty() || nv.CallerName != nv.FieldPathRoot)
                return "";
            key = nv.FieldPathRoot + (nv.MovePathKey.front() == '[' ? "" : ".") + nv.MovePathKey;
        }
        else if (nv.FieldPathText.starts_with(nv.FieldPathRoot + "."))
            key = nv.FieldPathText;
        else if (size_t dot = nv.FieldPathText.find('.'); dot != std::string::npos)
            key = nv.FieldPathRoot + nv.FieldPathText.substr(dot);
        else
            return "";
        // A path rooted IN a struct value local is exact; any other root (pointer, parameter,
        // `this`, alias, static local, global, element) is indirect - see nulldf::InterleaveIndirectClobbers.
        if (!rootIsParameter && !global && !root->TypeAndValue.Pointer && !root->IsStaticLocal
            && !root->IsAliasBorrow && !root->TypeAndValue.IsAlias
            && !nv.IsElementAccess && !nv.FieldPathThroughPointer)
        {
            indirectNullRoots_.erase(key);
            return key;
        }
        indirectNullRoots_[key] = global ? globalStorage : root->Storage;
        return key;
    }

void LLVMBackend::RecordNullDerefFor(const NamedVariable& nv, int line, int col)
{
        if (const auto* join = FindUniqueFieldReadJoin(nv.Primary); join != nullptr)
        {
            for (const auto& source : join->Sources)
                if (!source.NullKey.empty()) RecordNullDeref(source.NullKey, line, col);
            return;
        }
        // A consumed `unique` field is null like a moved local, keyed by its full path ("o.b.p").
        if (!nv.FieldName.empty() || nv.RootIsBorrowedThisField)
        {
            if (std::string key = UniqueFieldNullKey(nv); !key.empty()) RecordNullDeref(key, line, col);
            if (!nv.FieldName.empty()) return;
        }
        if (nv.CallerName.empty() || nv.AddressEscaped) return;
        if (!(nv.ExplicitlyMovedNull || nv.PointeeMove || nv.IsOwning
              || nv.TypeAndValue.IsUnique
              || IsCoreUniqueType(nv.TypeAndValue.TypeName)))
            return;
        RecordNullDeref(nv.CallerName, line, col);
    }

std::string LLVMBackend::FieldMoveKey(const NamedVariable& nv)
{
        if (nv.MovePathHasDynamicIndex) return {};
        if (!nv.MovePathKey.empty())
        {
            // T281 tracks an array element itself, or a field below an indexed element. An
            // indexed member array (`node->children[i]`) keeps the pre-existing slot-move rules.
            const size_t closeIndex = nv.MovePathKey.find(']');
            if (closeIndex != std::string::npos
                && nv.MovePathKey.find('.', closeIndex + 1) == std::string::npos
                && !nv.FieldName.empty())
                return {};
            return nv.MovePathKey;
        }
        const std::string prefix = nv.CallerName + ".";
        if (!nv.CallerName.empty() && nv.FieldPathText.size() > prefix.size()
            && nv.FieldPathText.compare(0, prefix.size(), prefix) == 0)
            return nv.FieldPathText.substr(prefix.size());
        return nv.FieldName;
    }

void LLVMBackend::MarkVariableFieldMoved(const std::string& name, const std::string& field,
                                         const llvm::Value* fieldAddress)
{
        if (name.empty() || field.empty()) return;
        RecordMoveKillField(name, field);
        // The kill just logged: a path another name may reach (pointer, parameter, `this`,
        // static, alias, element) is clobberable like nulldf's indirect SetNull; a struct value
        // local only once its address is captured.
        auto track = [&](const NamedVariable& binding, bool parameter) {
            if (!builder || !builder->GetInsertBlock()) return;
            llvm::Function* F = builder->GetInsertBlock()->getParent();
            auto log = moveEventLog_.find(F);
            if (log == moveEventLog_.end() || log->second.empty()) return;
            movedf::Event& kill = log->second.back();
            if (kill.kind != movedf::EventKind::KillField || kill.name != name || kill.field != field) return;
            const bool indirect = parameter || binding.TypeAndValue.Pointer || binding.IsStaticLocal
                || binding.IsAliasBorrow || binding.TypeAndValue.IsAlias || field.front() == '[';
            // An unspilled parameter (`this`) has no storage: nothing can rebind it.
            if (!indirect && !llvm::isa_and_nonnull<llvm::AllocaInst>(binding.Storage)) return;
            if (fieldAddress == nullptr || !fieldAddress->getType()->isPointerTy()) return;
            kill.clobberable = true;
            kill.direct = !indirect;
            kill.movedAddress = const_cast<llvm::Value*>(fieldAddress);
            kill.root = binding.Storage;
            fieldMoveSites_.push_back({ F, log->second.size() - 1, indirectNullSetSeq_++, true });
        };
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
            {
                movedf::MarkFieldPathMoved(it->second.MovedFields, field);
                MarkNonLocalViewFieldMoved(it->second.Storage, field);
                track(it->second, false);
                return;
            }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
            {
                movedf::MarkFieldPathMoved(it->second.MovedFields, field);
                MarkNonLocalViewFieldMoved(it->second.Storage, field);
                track(it->second, true);
                return;
            }
        }
    }

void LLVMBackend::MarkVariableFieldUnmoved(const std::string& name, const std::string& field)
{
        if (name.empty() || field.empty()) return;
        RecordMoveGenReviveField(name, field);
        for (auto& frame : std::ranges::reverse_view(stackNamedVariable))
        {
            if (auto it = frame.namedVariable.find(name); it != frame.namedVariable.end())
                {
                    movedf::ReviveFieldPath(it->second.MovedFields, field);
                    return;
                }
            if (auto it = frame.functionArgument.find(name); it != frame.functionArgument.end())
                {
                    movedf::ReviveFieldPath(it->second.MovedFields, field);
                    return;
                }
        }
    }

bool LLVMBackend::FieldMoveClobbered(const std::string& name, const std::string& field) const
{
        if (fieldMoveSites_.empty() || !builder || !builder->GetInsertBlock()) return false;
        llvm::BasicBlock* at = builder->GetInsertBlock();
        llvm::Function* F = at->getParent();
        auto log = moveEventLog_.find(F);
        if (log == moveEventLog_.end()) return false;
        // Every kill of the path in this function must be a tracked site: an untracked one stays live.
        std::unordered_map<size_t, const FieldMoveSite*> sites;
        for (const auto& site : fieldMoveSites_)
            if (site.function == F) sites.emplace(site.eventIndex, &site);
        bool any = false;
        for (size_t index = 0; index < log->second.size(); ++index)
        {
            const movedf::Event& kill = log->second[index];
            if (kill.kind != movedf::EventKind::KillField || kill.name != name || kill.field != field) continue;
            auto found = sites.find(index);
            if (found == sites.end()) return false;
            if (found->second->pending || !kill.clobberable || !kill.anchored) return false;
            // The function is still being emitted: provenance is judged on the IR so far.
            movedf::ReachQuery query(kill.root, kill.direct, kill.movedAddress);
            auto clobbers = [&](const llvm::Instruction& inst) { return query.Clobbers(inst); };
            if (!movedf::ClobberedOnEveryPath(kill, at, builder->GetInsertPoint(), clobbers)) return false;
            any = true;
        }
        return any;
}

std::string LLVMBackend::MovedUseSubject(const NamedVariable& nv) const
{
        if (nv.IsMoved) return nv.CallerName;
        const std::string movePath = FieldMoveKey(nv);
        if (!movePath.empty() && movedf::IsFieldPathMoved(nv.MovedFields, movePath)
            && !FieldMoveClobbered(nv.CallerName, movePath))
            return movedf::DisplayPath(nv.CallerName, movePath);
        if (!nv.CallerName.empty())
        {
            for (const auto& frame : std::ranges::reverse_view(stackNamedVariable))
            {
                const NamedVariable* binding = nullptr;
                if (auto it = frame.namedVariable.find(nv.CallerName); it != frame.namedVariable.end())
                    binding = &it->second;
                else if (auto it = frame.functionArgument.find(nv.CallerName);
                         it != frame.functionArgument.end())
                    binding = &it->second;
                if (binding == nullptr) continue;
                if (binding->IsMoved) return nv.CallerName;
                if (!movePath.empty() && movedf::IsFieldPathMoved(binding->MovedFields, movePath)
                    && !FieldMoveClobbered(nv.CallerName, movePath))
                    return movedf::DisplayPath(nv.CallerName, movePath);
                break;
            }
        }
        return "";
}

/*
 * The sret temporary holding a lowered CFlat struct call result, when `value` is that result:
 * the most recent one, or any earlier result of the same full expression (a load from its own
 * sret slot that is still a produced temporary). Null otherwise.
 */
llvm::AllocaInst* LLVMBackend::LoweredSretTempOf(llvm::Value* value, llvm::Type* type) const
{
        if (value == nullptr || type == nullptr) return nullptr;
        llvm::AllocaInst* slot = nullptr;
        if (value == lastLoweredRetValue_)
            slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(lastLoweredRetTemp_);
        else if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
                 load != nullptr && IsProducedTempValue(value))
            slot = llvm::dyn_cast<llvm::AllocaInst>(load->getPointerOperand());
        if (slot == nullptr || slot->getAllocatedType() != type) return nullptr;
        return slot;
}
