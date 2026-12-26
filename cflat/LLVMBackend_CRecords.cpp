#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <bit>
#include <cctype>
#include <cstring>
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

bool LLVMBackend::BindLazyCxxStdField(llvm::StructType* owner, const TypeAndValue& stored,
                                      TypeAndValue& bound, bool quiet)
{
        if (owner == nullptr || stored.ConstArraySize == 0 || stored.Pointer
            || stored.VariableName.empty() || !stored.Rare.get().ConstInnerDimensions.empty()
            || (stored.TypeName != "u8" && stored.TypeName != "u16" && stored.TypeName != "u32"
                && stored.TypeName != "u64"))
            return false;
        auto ownerIt0 = cxxOpaqueFieldOwners_.find(owner);
        if (ownerIt0 == cxxOpaqueFieldOwners_.end()) return false;
        const std::string ownerName = ownerIt0->second;
        auto dataIt = dataStructures.find(ownerName);
        if (dataIt == dataStructures.end() || dataIt->second.StructType != owner
            || cxxRecords_.count(ownerName) == 0)
            return false;
        auto recordIt = cxxRecordEntries_.find(ownerName);
        if (recordIt == cxxRecordEntries_.end() || recordIt->second.name.starts_with("std."))
            return false;
        const CRecordFieldEntry* field = nullptr;
        for (const CRecordFieldEntry& f : recordIt->second.fields)
            if (f.name == stored.VariableName) { field = &f; break; }
        if (field == nullptr || field->isBitfield || field->sizeBytes == 0) return false;

        const std::string spelling = CxxMemberValueSpelling(field->ctype);
        const bool isStringAlias = spelling == "std::string";
        if ((spelling.find('<') == std::string::npos && !isStringAlias)
            || spelling.find("__cflat_user::") != std::string::npos
            || spelling.find("type-parameter-") != std::string::npos
            || (!isStringAlias && spelling.rfind("std::", 0) != 0))
            return false;
        int angleDepth = 0;
        for (char ch : field->ctype)
        {
            if (ch == '<') ++angleDepth;
            else if (ch == '>' && angleDepth > 0) --angleDepth;
            else if (angleDepth == 0 && (ch == '*' || ch == '&' || ch == '[')) return false;
        }
        std::string className;
        const bool isStdFunction = IsTopLevelStdFunctionSpelling(spelling);
        std::string identity;
        if (isStdFunction)
        {
            auto ownerIt = cxxTypeOwnerGroup_.find(ownerName);
            if (ownerIt == cxxTypeOwnerGroup_.end())
            {
                if (!quiet) LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': "
                                "no owning header request group",
                                { field->name, DisplayCxxClassName(ownerName), spelling });
                return false;
            }
            CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, ownerName);
            if (group.headers.empty())
            {
                if (!quiet) LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': "
                                "no header is available to request the specialization",
                                { field->name, DisplayCxxClassName(ownerName), spelling });
                return false;
            }
            CxxRequestGroupScope groupScope(*this, &group);
            std::string requestError;
            className = StdFunctionSpecializationForSpelling(spelling, &requestError);
            if (className.empty())
            {
                if (!quiet) LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': {}",
                                { field->name, DisplayCxxClassName(ownerName), spelling,
                                  requestError.empty() ? "unrecognized std::function signature"
                                                       : requestError });
                return false;
            }
            identity = className;
        }
        else
        {
            identity = CanonicalCxxForeignIdentity(
                CxxFieldIdentitySpelling(spelling));
            if (identity.empty()) return false;
        }

        if (!isStdFunction
            && (cxxForeignRequests_.count(identity) == 0
                || cxxForeignDefinitions_.count(identity) == 0))
        {
            auto ownerIt = cxxTypeOwnerGroup_.find(ownerName);
            if (ownerIt == cxxTypeOwnerGroup_.end()) return false;
            CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, ownerName);
            if (group.headers.empty()) return false;
            CxxRequestGroupScope groupScope(*this, &group);
            std::string error;
            if (!RequestCxxForeignType(identity, spelling, error, /*needDefinitions*/ true,
                                       /*explicitInstantiation*/ true))
                return false;
        }
        else if (!isStdFunction && !cxxForeignRequests_[identity].empty())
        {
            return false;
        }

        TypeAndValue mapped;
        if (isStdFunction)
            mapped.TypeName = className;
        else if (!MapCTypeToTypeAndValue(spelling, mapped, /*cxxBoundary*/ true)) return false;
        if (mapped.Pointer
            || mapped.ConstArraySize != 0 || cxxRecords_.count(mapped.TypeName) == 0)
        {
            if (!isStdFunction) return false;
            if (!quiet) LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': "
                            "the requested CFlat specialization is unavailable",
                            { field->name, DisplayCxxClassName(ownerName), spelling });
            return false;
        }
        auto* classTy = GetType(mapped);
        if (classTy == nullptr || !classTy->isSized())
        {
            if (!isStdFunction) return false;
            if (!quiet) LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': "
                            "the requested CFlat specialization has no usable layout",
                            { field->name, DisplayCxxClassName(ownerName), spelling });
            return false;
        }
        const llvm::DataLayout& dl = module->getDataLayout();
        const uint64_t size = (uint64_t)dl.getTypeAllocSize(classTy);
        const uint64_t align = (uint64_t)dl.getABITypeAlign(classTy).value();
        if (size != field->sizeBytes || align > field->alignBytes)
        {
            if (!isStdFunction) return false;
            if (!quiet) LogErrorMessage("C++ field '{}' of '{}' has type '{}' whose CFlat layout "
                            "({} bytes, align {}) differs from C++ ({} bytes, align {}); "
                            "it stays opaque storage",
                            { field->name, DisplayCxxClassName(ownerName), spelling,
                              std::to_string(size), std::to_string(align),
                              std::to_string(field->sizeBytes), std::to_string(field->alignBytes) });
            return false;
        }
        bound = mapped;
        bound.VariableName = stored.VariableName;
        if (stored.Rare.engaged() || bound.Rare.engaged())
            bound.Rare.mut().GuardedBy = stored.Rare.get().GuardedBy;
        return true;
}

void LLVMBackend::MarkPointerFieldTarget(const std::string& ctype, TypeAndValue& tv, bool isCxx)
{
        // Keep a pointer field's known one-level shape when taking its address.
        if (tv.Pointer && !tv.ElemPointer && !tv.IsFunctionPointer && !tv.IsCxxRef())
            tv.PointerDepth = 1;
        if (!isCxx) return;
        // `const char* p`: the pointee stays const for C++ overload choice; a class-typed
        // const field makes its object read-only to the C++ receiver checks.
        if (tv.Pointer && !tv.IsFunctionPointer)
            tv.ConstMask |= CxxSpellingPointeeConstMask(ctype, tv.ValuePointerDepth());
        if (CxxSpellingHasVolatileTarget(ctype))
            tv.IsCxxPointeeVolatile = true;
}

// True when a std::function anywhere in the spelling has a signature our closure type cannot name:
// it spells a reference parameter as a pointer and drops a pointee's const, so the request would
// name another C++ class.
static bool StdFunctionSignatureLosesSpelling(const std::string& spelling)
{
        for (size_t at = spelling.find("function<"); at != std::string::npos;
             at = spelling.find("function<", at + 1))
        {
            if (at > 0 && (std::isalnum((unsigned char)spelling[at - 1]) || spelling[at - 1] == '_')) continue;
            bool reference = false, pointer = false;
            size_t end = at + 8;
            for (int depth = 0; end < spelling.size(); ++end)
            {
                if (spelling[end] == '<') ++depth;
                else if (spelling[end] == '>' && --depth == 0) break;
                else if (spelling[end] == '&') reference = true;
                else if (spelling[end] == '*') pointer = true;
            }
            const size_t constAt = spelling.find("const", at);
            if (reference || (pointer && constAt != std::string::npos && constAt < end)) return true;
        }
        return false;
}

// A C++ reference member whose referent class was unbound at registration is an opaque
// blob (its spelling did not map). On first read, request the referent and re-type the field as
// the reference it is, so the slot loads its pointer like a bound reference member.
bool LLVMBackend::RebindCxxRefMemberField(const std::string& ownerName, const std::string& fieldName,
                                          TypeAndValue& stored)
{
        // Two shapes for an unmapped referent: an opaque blob, or a plain `void *` slot.
        const bool blobSlot = stored.ConstArraySize != 0 && !stored.Pointer
            && (stored.TypeName == "u8" || stored.TypeName == "u16" || stored.TypeName == "u32"
                || stored.TypeName == "u64");
        const bool voidSlot = stored.Pointer && stored.TypeName == "void";
        if (!blobSlot && !voidSlot) return false;
        std::string ctype;
        bool isReference = false;
        if (!CxxRecordFieldTypeSpelling(ownerName, fieldName, ctype, &isReference)) return false;
        // A plain pointer member (`T *`) whose pointee was unmapped is a `void *` slot: bind the pointee alike.
        if (!isReference && (!voidSlot || ctype.empty() || ctype.back() != '*')) return false;
        TypeAndValue bound;
        if (!BindCxxRefMemberReferent(ownerName, fieldName, bound))
        {
            // An untyped slot is unusable for a std::function reference, so its read is refused here.
            const std::string referent = CxxMemberValueSpelling(ctype);
            if (isReference && (IsTopLevelStdFunctionSpelling(referent)
                                || StdFunctionSignatureLosesSpelling(referent)))
                LogErrorMessage("cannot bind C++ field '{}' of '{}' with type '{}': "
                                "the requested CFlat specialization is unavailable",
                                { fieldName, DisplayCxxClassName(ownerName), referent });
            return false;
        }
        TypeAndValue mapped;
        if (!isReference)
        {
            if (!MapCTypeToTypeAndValue(ctype, mapped, /*cxxBoundary*/ true) || !mapped.Pointer
                || mapped.IsAlias)
                return false;
        }
        else if (IsTopLevelStdFunctionSpelling(CxxMemberValueSpelling(ctype)))
        {
            // A std::function referent is its class (like the by-value field), not a closure value.
            mapped = bound;
            mapped.Pointer = true;
            mapped.IsAlias = true;
            mapped.MarkCxxRef();
            mapped.SetCxxConstRef(CxxParamIsConstLvalueReference(ctype));
        }
        else
        {
            if (!MapCTypeToTypeAndValue(ctype, mapped, /*cxxBoundary*/ true)) return false;
            MarkCxxReferenceField(ctype, mapped, true);
        }
        if (isReference && (!mapped.IsAlias || !mapped.Pointer)) return false;
        mapped.VariableName = stored.VariableName;
        mapped.IsCxxMutableField = stored.IsCxxMutableField;
        if (stored.Rare.engaged() || mapped.Rare.engaged())
            mapped.Rare.mut().GuardedBy = stored.Rare.get().GuardedBy;
        MarkPointerFieldTarget(ctype, mapped, true);
        if (!isReference)
        {
            mapped.CxxTopLevelConst = stored.CxxTopLevelConst;
            mapped.CxxTopLevelVolatile = stored.CxxTopLevelVolatile;
        }
        stored = std::move(mapped);
        return true;
}

// Request the referent class of a C++ reference (or pointer) member at its first read.
// Refuses (false) quietly; the caller keeps the field unbound and the access reports its error.
bool LLVMBackend::BindCxxRefMemberReferent(const std::string& ownerName,
                                           const std::string& fieldName, TypeAndValue& bound)
{
        std::string ctype;
        if (!CxxRecordFieldTypeSpelling(ownerName, fieldName, ctype)) return false;
        const std::string spelling = CxxMemberValueSpelling(ctype);
        // Only the referent itself must be a plain class; `*` or `&` inside its template arguments is fine.
        bool plainClass = !CxxSpellingHasTopLevelParen(spelling);
        for (size_t i = 0, depth = 0; i < spelling.size() && plainClass; ++i)
        {
            if (spelling[i] == '<') ++depth;
            else if (spelling[i] == '>' && depth > 0) --depth;
            else if (depth == 0 && (spelling[i] == '*' || spelling[i] == '&' || spelling[i] == '['))
                plainClass = false;
        }
        if (spelling.empty() || spelling == "void" || !plainClass
            || spelling.find("__cflat_user::") != std::string::npos
            || spelling.find("type-parameter-") != std::string::npos)
            return false;
        if (StdFunctionSignatureLosesSpelling(spelling)) return false;
        auto ownerIt = cxxTypeOwnerGroup_.find(ownerName);
        if (ownerIt == cxxTypeOwnerGroup_.end()) return false;
        CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, ownerName);
        if (group.headers.empty()) return false;
        // A std::function referent is requested as its class specialization, as BindLazyCxxStdField does.
        if (IsTopLevelStdFunctionSpelling(spelling))
        {
            CxxRequestGroupScope groupScope(*this, &group);
            std::string requestError;
            const std::string className = StdFunctionSpecializationForSpelling(spelling, &requestError);
            if (className.empty() || cxxRecords_.count(className) == 0) return false;
            auto* classTy = GetType(TypeAndValue{ .TypeName = className });
            if (classTy == nullptr || !classTy->isSized()) return false;
            bound = TypeAndValue{ .TypeName = className };
            return true;
        }
        const std::string identity = CanonicalCxxForeignIdentity(CxxFieldIdentitySpelling(spelling));
        if (identity.empty()) return false;
        if (cxxForeignRequests_.count(identity) == 0 || cxxForeignDefinitions_.count(identity) == 0)
        {
            CxxRequestGroupScope groupScope(*this, &group);
            std::string error;
            if (!RequestCxxForeignType(identity, spelling, error, /*needDefinitions*/ true,
                                       /*explicitInstantiation*/ true))
                return false;
        }
        TypeAndValue mapped;
        if (!MapCTypeToTypeAndValue(spelling, mapped, /*cxxBoundary*/ true)) return false;
        if (mapped.Pointer || mapped.ConstArraySize != 0 || cxxRecords_.count(mapped.TypeName) == 0)
            return false;
        auto* classTy = GetType(mapped);
        if (classTy == nullptr || !classTy->isSized()) return false;
        bound = mapped;
        return true;
}

void LLVMBackend::RequestCxxMemberTypes(const std::vector<CRecordEntry>& records,
                                        const std::string& prefixSource,
                                        bool incompletePrefix)
{
        std::vector<CxxRequestItem> items;
        CollectCxxMemberRequestItems(records, items);
        CxxExtractionStageTimer requestStage(verbose, "member-signature type requests", items.size());
        for (const CxxRequestItem& item : items)
        {
            if (prefixSource.empty()
                && item.cxxSpelling.find("__cflat_user::") != std::string::npos)
                continue;
            std::string error;
            RequestCxxForeignType(item.cflatName, item.cxxSpelling, error, item.needDefinitions,
                                  item.explicitInstantiation, incompletePrefix, {}, prefixSource,
                                  /*persistOnSuccess*/ !incompletePrefix);
        }
}

bool LLVMBackend::HasCxxClassTemplate(const std::string& baseName) const
{
        if (baseName.empty()) return false;
        if (cxxClassTemplateParameters_.count(baseName) != 0) return true;
        return cxxClassTemplateParameters_.count(ResolveQualifiedName(baseName)) != 0;
}

bool LLVMBackend::CompleteCxxTemplateTypeArgs(const std::string& baseName,
                                               std::vector<std::string>& typeArgs)
{
        if (AnyGenericTypeTemplateNamed(baseName)) return false;
        auto found = cxxClassTemplateParameters_.find(baseName);
        if (found == cxxClassTemplateParameters_.end())
        {
            const std::string qualified = ResolveQualifiedName(baseName);
            found = cxxClassTemplateParameters_.find(qualified);
        }
        if (found == cxxClassTemplateParameters_.end()
            || typeArgs.size() >= found->second.parameters.size())
            return false;

        std::vector<std::string> completed = typeArgs;
        const auto& parameters = found->second.parameters;
        auto substituteTemplateParameter = [](std::string spelling, const std::string& name,
                                              const std::string& replacement) {
            if (name.empty()) return spelling;
            auto isIdentifierChar = [](unsigned char ch) {
                return std::isalnum(ch) || ch == '_';
            };
            size_t pos = 0;
            while ((pos = spelling.find(name, pos)) != std::string::npos)
            {
                const size_t end = pos + name.size();
                const bool leftBoundary = pos == 0
                    || !isIdentifierChar(static_cast<unsigned char>(spelling[pos - 1]));
                const bool rightBoundary = end == spelling.size()
                    || !isIdentifierChar(static_cast<unsigned char>(spelling[end]));
                if (leftBoundary && rightBoundary)
                {
                    spelling.replace(pos, name.size(), replacement);
                    pos += replacement.size();
                }
                else
                    pos = end;
            }
            return spelling;
        };
        for (size_t i = completed.size(); i < parameters.size(); ++i)
        {
            const auto& parameter = parameters[i];
            if (!parameter.hasDefault) return false;
            if (parameter.defaultParameterIndex >= 0)
            {
                const size_t index = (size_t)parameter.defaultParameterIndex;
                if (index >= completed.size()) return false;
                completed.push_back(completed[index]);
            }
            else if (parameter.kind == 'T')
            {
                std::string defaultSpelling = parameter.defaultArgument;
                for (size_t prior = 0; prior < i; ++prior)
                {
                    std::string cxxArgument = completed[prior];
                    if (parameters[prior].kind != 'N'
                        && !CxxTemplateArgSpellingForCflatType(completed[prior], cxxArgument))
                            return false;
                    defaultSpelling = substituteTemplateParameter(
                        std::move(defaultSpelling), parameters[prior].name, cxxArgument);
                }
                TypeAndValue defaultType;
                if (!MapCTypeToTypeAndValue(defaultSpelling, defaultType,
                                            /*cxxBoundary*/ true))
                    return false;
                if (defaultType.ConstMask != 0 || defaultType.IsCxxPointeeVolatile)
                    return false;
                auto defaultSpellingRoundTrips = [&](const TypeAndValue& mappedType,
                                                     const std::string& originalSpelling) {
                    std::string cflatArgument = mappedType.TypeName;
                    cflatArgument.append((size_t)mappedType.ValuePointerDepth(), '*');
                    std::string roundTrip;
                    return CxxTemplateArgSpellingForCflatType(cflatArgument, roundTrip)
                        && CanonicalCxxForeignIdentity(roundTrip)
                            == CanonicalCxxForeignIdentity(originalSpelling);
                };
                if (defaultType.IsFunctionPointer)
                {
                    std::vector<std::pair<std::string, int>> fnParams;
                    std::vector<int64_t> fnParamConsts;
                    std::vector<bool> fnParamAliases;
                    for (const auto& fnParam : defaultType.Rare.get().FuncPtrParams)
                    {
                        fnParams.push_back({ fnParam.TypeName,
                            ReconcilePointerDepth(fnParam.Pointer, fnParam.PointerDepth) });
                        fnParamConsts.push_back(fnParam.ConstMask);
                        fnParamAliases.push_back(fnParam.IsAlias);
                    }
                    std::string encoded = BuildEncodedClosureName(this, true,
                        defaultType.Rare.get().FuncPtrReturnTypeName,
                        ReconcilePointerDepth(defaultType.FuncPtrReturnPointer,
                                              defaultType.FuncPtrReturnPointerDepth),
                        fnParams, defaultType.FuncPtrReturnConstMask, &fnParamConsts, nullptr, &fnParamAliases,
                        defaultType.FuncPtrReturnAlias);
                    RegisterEncodedClosureType(encoded, defaultType);
                    std::string roundTrip;
                    if (!CxxTemplateArgSpellingForCflatType(encoded, roundTrip)
                        || CanonicalCxxForeignIdentity(roundTrip)
                            != CanonicalCxxForeignIdentity(defaultSpelling))
                        return false;
                    completed.push_back(std::move(encoded));
                    continue;
                }
                std::string argument = defaultType.TypeName;
                argument.append((size_t)defaultType.ValuePointerDepth(), '*');
                if (!defaultSpellingRoundTrips(defaultType, defaultSpelling)) return false;
                completed.push_back(std::move(argument));
            }
            else if (parameter.kind == 'N')
            {
                if (parameter.defaultArgument.empty()) return false;
                const std::string& value = parameter.defaultArgument;
                completed.push_back(value == "true" ? "1" : value == "false" ? "0" : value);
            }
            else
                return false;
        }
        typeArgs = std::move(completed);
        return true;
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::TryResolveDefaultedCxxGenericBaseAlias(
    const std::string& alias, std::string& resolvedType, std::string& error)
{
        resolvedType.clear();
        error.clear();
        if (!HasCxxImportGroup()) return false;
        std::string resolvedAlias = alias;
        if (!IsGenericBaseAlias(resolvedAlias))
        {
            resolvedAlias = ResolveQualifiedName(alias);
            if (!IsGenericBaseAlias(resolvedAlias)) return false;
        }
        std::string baseName = ResolveGenericBaseAlias(resolvedAlias);
        std::vector<std::string> typeArgs;
        if (HasCxxAliasTemplate(baseName))
            ResolveGenericAliasSpelling(baseName, typeArgs, false);
        if (!HasCxxClassTemplate(baseName)) return false;
        const bool completeArgs = CompleteCxxTemplateTypeArgs(baseName, typeArgs);
        if (!completeArgs)
        {
            auto parameters = cxxClassTemplateParameters_.find(baseName);
            if (parameters == cxxClassTemplateParameters_.end())
                parameters = cxxClassTemplateParameters_.find(ResolveQualifiedName(baseName));
            if (parameters != cxxClassTemplateParameters_.end()
                && !AnyGenericTypeTemplateNamed(baseName))
            {
                std::string missing;
                for (size_t i = typeArgs.size(); i < parameters->second.parameters.size(); ++i)
                {
                    const auto& parameter = parameters->second.parameters[i];
                    if (parameter.hasDefault) continue;
                    if (!missing.empty()) missing += ", ";
                    missing += parameter.name.empty()
                        ? std::format("#{}", i + 1) : parameter.name;
                }
                if (!missing.empty())
                    error = std::format("C++ template alias '{}' requires explicit template "
                        "argument(s) for parameter(s) without defaults: {}", alias, missing);
            }
            return false;
        }
        const std::string mangledName = MangleGenericInstance(*this, baseName, typeArgs);
        if (!TryRequestCxxType(baseName, typeArgs, mangledName, error)
            && !IsCxxForeignTypeRegistered(ResolveTypeAlias(mangledName)))
            return false;
        error.clear();
        resolvedType = ResolveTypeAlias(mangledName);
        return !resolvedType.empty();
}

/*
 * Entry point for both ParseDeclarationSpecifiers copies: build the C++ spelling from the CFlat
 * name (`std.vector` + { int } -> `std::vector<int>`) and request it. `typeArgs` empty means a
 * plain dotted name (`std.string`), which may still be a typedef for a specialization.
 */
bool LLVMBackend::TryRequestCxxType(const std::string& baseName,
                                    const std::vector<std::string>& typeArgs,
                                    const std::string& cflatName, std::string& error,
                                    bool deferIncompleteCodegen)
{
        error.clear();
        if (!HasCxxImportGroup()) return false;
        if (!typeArgs.empty())
            if (const size_t dot = baseName.rfind('.'); dot != std::string::npos && dot > 0
                && dot + 1 < baseName.size())
            {
                const std::string parent = ResolveTypeAlias(
                    ResolveQualifiedName(baseName.substr(0, dot)));
                if (IsCxxForeignTypeRegistered(parent))
                    if (TryRequestCxxMemberTemplateType(
                            parent, baseName.substr(dot + 1), typeArgs, cflatName, error))
                        return true;
                    else if (!error.empty())
                        return false;
            }
        if (typeArgs.empty() && GlobalVariableStorage(cflatName) != nullptr)
            return false;
        // A nested class of a C++ class-template instance ('tp.TT$int.In'): a '$' key is no C++
        // name, so the nested leaf is requested under its registered instance owner.
        if (typeArgs.empty() && baseName == cflatName && cflatName.find('$') != std::string::npos
            && !IsCxxForeignTypeRegistered(cflatName) && EnsureCxxNestedInstanceRecord(cflatName))
            return true;
        if (!typeArgs.empty() && activeCxxRequestGroup_ == nullptr)
        {
            std::string cxxBase = baseName;
            size_t pos = 0;
            while ((pos = cxxBase.find('.', pos)) != std::string::npos)
            { cxxBase.replace(pos, 1, "::"); pos += 2; }
            if (auto owner = cxxTemplateOwnerGroup_.find(cxxBase);
                owner != cxxTemplateOwnerGroup_.end()
                && cxxCflatToCxxSpelling_.count(cflatName) != 0
                && CxxTemplateDefineMismatch(cxxBase,
                    cxxCflatToCxxSpelling_.at(cflatName),
                    cflatName, owner->second, {}, error))
                return false;
        }
        // Bare names are C++ candidates only when a header published that global template name.
        const bool unqualifiedTemplateRequest = !typeArgs.empty()
            && baseName.find('.') == std::string::npos
            && std::any_of(cxxImportGroups_.begin(), cxxImportGroups_.end(),
                [&](const CxxImportGroup& group) {
                    return group.publishedNames.count(baseName) != 0;
                });
        if (baseName.find('.') == std::string::npos
            && !(typeArgs.empty() && cxxLazyAliasSpecializations_.count(baseName) != 0)
            && !unqualifiedTemplateRequest)
        {
            /*
             * An unknown plain name may be a global C typedef the imported headers reach but do
             * not bind (`uint32_t` through <cstdint>): clang resolves it, so ask. Only a typedef
             * of a builtin binds; anything else is the ordinary unknown-type path.
             */
            if (!typeArgs.empty() || baseName != cflatName || baseName.empty()
                || baseName.find_first_of("<>$*[ ") != std::string::npos
                || IsKnownTypeName(baseName) || FindFunctionTypeAlias(baseName) != nullptr
                || IsTypeArgTypeKey(baseName) || IsCxxLazyAliasSpecialization(baseName))
                return false;
            if (auto seen = cxxForeignRequests_.find(baseName); seen != cxxForeignRequests_.end())
            {
                error = seen->second;
                return error.empty();
            }
            static const std::unordered_set<std::string> keywords = {
                "unsigned", "signed", "const", "volatile", "struct", "union", "enum", "class" };
            // A generic's own type parameter (T, TSelf) is not a C name; asking would parse a header.
            auto isTypeParam = [&](const auto& paramMap) {
                for (const auto& [owner, params] : paramMap)
                    if (std::find(params.begin(), params.end(), baseName) != params.end()) return true;
                return false;
            };
            if (keywords.count(baseName) != 0 || isTypeParam(gts.genericStructTypeParams)
                || isTypeParam(gts.genericFunctionTypeParams) || isTypeParam(gts.genericInterfaceTypeParams))
            {
                cxxForeignRequests_[baseName] = "unresolved";
                return false;
            }
            std::string scalarError;
            const bool bound = RequestCxxTypeInOwningGroup(baseName, baseName, "::" + baseName, {},
                                                           scalarError);
            if (!bound) cxxForeignRequests_[baseName] = scalarError.empty() ? "unresolved" : scalarError;
            return bound;
        }
        if (IsCxxForeignTypeRegistered(cflatName) && !cxxTentativeTypes_.count(cflatName))
        {
            /*
             * A forward-only specialization shell (an import that merely declares the template)
             * is requested once more per import-group set, so a group that defines it wins.
             */
            if (!typeArgs.empty() && activeCxxRequestGroup_ == nullptr
                && CxxOpaqueShellAwaitsDefinition(cflatName, baseName))
            {
                cxxOpaqueShellCompletionTries_[cflatName] = cxxImportGroups_.size();
                completingCxxOpaqueShell_ = true;
                return RequestCxxType(baseName, typeArgs, cflatName, error, deferIncompleteCodegen);
            }
            // A spelling recorded without any struct behind it (a member signature published the
            // spelling, but no request ever materialized the class under THIS identity) is not a
            // registration a declaration can use: request it now under its recorded spelling.
            if (dataStructures.count(cflatName) == 0 && ResolveTypeAlias(cflatName) == cflatName)
            {
                auto spellingIt = cxxCflatToCxxSpelling_.find(cflatName);
                auto ownerIt = cxxTypeOwnerGroup_.find(cflatName);
                if (verbose)
                    std::cout << std::format("[verbose]   C++ type '{}' was spelled but never "
                                             "materialized; requesting '{}'\n",
                                             cflatName, spellingIt->second);
                if (ownerIt != cxxTypeOwnerGroup_.end())
                {
                    CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, cflatName);
                    if (!group.headers.empty())
                    {
                        CxxRequestGroupScope groupScope(*this, &group);
                        cxxForeignRequests_.erase(cflatName);
                        return RequestCxxForeignType(cflatName, spellingIt->second, error,
                                                     /*needDefinitions*/ true,
                                                     /*explicitInstantiation*/ true);
                    }
                }
                if (activeCxxRequestGroup_ != nullptr)
                {
                    cxxForeignRequests_.erase(cflatName);
                    return RequestCxxForeignType(cflatName, spellingIt->second, error,
                                                 /*needDefinitions*/ true,
                                                 /*explicitInstantiation*/ true);
                }
            }
            // A nested type exposed through operator* may have been registered layout-only.
            // A later explicit use can need inline member bodies, so upgrade that registration
            // instead of treating the layout-only request as complete.
            if (cxxForeignDefinitions_.count(cflatName) == 0
                && cxxForeignRequests_.count(cflatName) != 0)
            {
                auto spellingIt = cxxCflatToCxxSpelling_.find(cflatName);
                auto ownerIt = cxxTypeOwnerGroup_.find(cflatName);
                if (spellingIt != cxxCflatToCxxSpelling_.end()
                    && ownerIt != cxxTypeOwnerGroup_.end())
                {
                    CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, cflatName);
                    if (!group.headers.empty())
                    {
                        CxxRequestGroupScope groupScope(*this, &group);
                        return RequestCxxForeignType(cflatName, spellingIt->second, error,
                                                     /*needDefinitions*/ true,
                                                     /*explicitInstantiation*/ true);
                    }
                }
            }
            return true;
        }
        if (typeArgs.empty())
            if (auto lazy = cxxLazyAliasSpecializations_.find(baseName);
                lazy != cxxLazyAliasSpecializations_.end())
            {
                const std::string& spelling = lazy->second;
                if (activeCxxRequestGroup_ != nullptr)
                    return RequestCxxForeignType(baseName, spelling, error);
                std::string cxxBase = spelling.substr(0, spelling.find('<'));
                while (!cxxBase.empty() && std::isspace((unsigned char)cxxBase.back())) cxxBase.pop_back();
                return RequestCxxTypeInOwningGroup(cxxBase, baseName, spelling, {}, error);
            }
        // A CFlat generic or generic interface owns its own instantiation path and its own
        // mangling; the two identities never mix (`list<std.vector<int>>` is a CFlat instantiation
        // whose element happens to be foreign).
        const StructData existingForeignShell = GetDataStructure(cflatName);
        const bool isOpaqueForeignShell = cflatName.find('$') != std::string::npos
            && existingForeignShell.StructType != nullptr
            && existingForeignShell.StructType->isOpaque();
        const bool cxxRecordTemplate = cxxRecords_.count(baseName) != 0;
        auto skipped = [&](const char* why) {
            if (verbose)
                std::cout << std::format("[verbose]   C++ type request for '{}' skipped: {}\n",
                                         cflatName, why);
            return false;
        };
        if (!isOpaqueForeignShell
            && !cxxRecordTemplate
            && (AnyGenericTypeTemplateNamed(baseName) || IsGenericInterfaceTemplateName(baseName)))
            return skipped("the name is a CFlat generic template");
        if (IsKnownTypeName(typeArgs.empty() ? baseName : cflatName)
            && !(deferIncompleteCodegen && cxxTentativeTypes_.count(cflatName)))
        {
            if (!isOpaqueForeignShell)
                return skipped("the name is already a known non-foreign type");
        }
        /*
         * An unknown dotted name is only a CANDIDATE foreign type when its leading segment came
         * from a C++ import. Without this, every forward reference to a CFlat type declared later
         * in the file (the ForwardRefScanner has not seen it yet) paid two clang parses of the
         * standard library, and a header that happens to declare the same qualified name would
         * capture the identity the CFlat definition is about to claim.
         */
        {
            const std::string lead = baseName.substr(0, baseName.find('.'));
            if (!unqualifiedTemplateRequest && cxxForeignNamespaces_.count(lead) == 0
                && cxxAnonymousNamespaceClassNames_.count(lead) == 0
                && !IsCxxForeignTypeRegistered(lead)
                && cxxCflatToCxxSpelling_.count(lead) == 0)
                return skipped("its leading segment is not an imported C++ namespace");
        }
        /*
         * A dotted name whose every segment was harvested as a C++ NAMESPACE (`std.chrono`) names a
         * namespace path, never a class. Probing it as a type finds nothing in ANY import group, so
         * the request would parse every group's headers once for a guaranteed failure.
         */
        if (typeArgs.empty() && baseName.find('.') != std::string::npos
            && cxxRecords_.count(baseName) == 0
            && cxxCflatToCxxSpelling_.count(baseName) == 0
            && !IsCxxForeignTypeRegistered(baseName))
        {
            if (IsCxxNamespacePath(baseName))
                return skipped("every segment names an imported C++ namespace");
        }
        return RequestCxxType(baseName, typeArgs, cflatName, error, deferIncompleteCodegen);
}

bool LLVMBackend::CxxOpaqueShellAwaitsDefinition(const std::string& cflatName,
                                                  const std::string& baseName)
{
        auto entry = cxxRecordEntries_.find(cflatName);
        if (entry == cxxRecordEntries_.end() || !entry->second.isOpaqueForward) return false;
        const StructData shell = GetDataStructure(cflatName);
        if (shell.StructType == nullptr || !shell.StructType->isOpaque()) return false;
        if (auto tried = cxxOpaqueShellCompletionTries_.find(cflatName);
            tried != cxxOpaqueShellCompletionTries_.end() && tried->second == cxxImportGroups_.size())
            return false;
        std::string cxxBase = baseName;
        size_t pos = 0;
        while ((pos = cxxBase.find('.', pos)) != std::string::npos)
        { cxxBase.replace(pos, 1, "::"); pos += 2; }
        // Only when another group published the template; probing every group would run
        // requests in unrelated live translation units.
        const auto owner = cxxTypeOwnerGroup_.find(cflatName);
        for (size_t group = 0; group < cxxImportGroups_.size(); ++group)
            if ((owner == cxxTypeOwnerGroup_.end() || group != owner->second)
                && cxxImportGroups_[group].publishedNames.count(cxxBase) != 0)
                return true;
        return false;
}

bool LLVMBackend::TryRequestCxxMemberTemplateType(const std::string& owner, const std::string& member,
                                                   const std::vector<std::string>& typeArgs,
                                                   const std::string& cflatName, std::string& error)
{
        error.clear();
        auto ownerSpelling = cxxCflatToCxxSpelling_.find(owner);
        if (!HasCxxImportGroup() || ownerSpelling == cxxCflatToCxxSpelling_.end()
            || !IsCxxForeignTypeRegistered(owner))
            return false;
        std::string canonicalOwner = CxxRecordCanonicalSpelling(owner);
        if (canonicalOwner.empty()) canonicalOwner = ownerSpelling->second;
        for (const char* prefix : { "class ", "struct ", "union " })
            if (canonicalOwner.rfind(prefix, 0) == 0)
            {
                canonicalOwner.erase(0, std::strlen(prefix));
                break;
            }
        std::string spelling = canonicalOwner + "::" + member;
        if (!typeArgs.empty())
        {
            spelling += "<";
            for (size_t i = 0; i < typeArgs.size(); ++i)
            {
                if (i != 0) spelling += ", ";
                std::string arg;
                if (!CxxTemplateArgSpellingForCflatType(typeArgs[i], arg))
                {
                    error = std::format("'{}' has no C++ spelling, so it cannot be a template "
                                        "argument of the nested C++ template '{}.{}'",
                                        typeArgs[i], owner, member);
                    return false;
                }
                spelling += arg;
            }
            spelling += ">";
        }

        if (auto ownerGroup = cxxTypeOwnerGroup_.find(owner); ownerGroup != cxxTypeOwnerGroup_.end())
        {
            CxxRequestGroup group = MakeCxxClassRequestGroup(ownerGroup->second, owner);
            if (!group.headers.empty())
            {
                CxxRequestGroupScope scope(*this, &group);
                return RequestCxxForeignType(cflatName, spelling, error,
                                             /*needDefinitions*/ true,
                                             /*explicitInstantiation*/ true);
            }
        }
        if (activeCxxRequestGroup_ != nullptr)
            return RequestCxxForeignType(cflatName, spelling, error,
                                         /*needDefinitions*/ true,
                                         /*explicitInstantiation*/ true);
        return false;
}

/*
 * A name under an imported C++ namespace that nothing bound (a system header binds nothing at
 * import): ask clang for `decltype(<base<args>>)` and, when it names a constant scalar variable
 * or variable-template specialization (std::numbers::pi, pi_v<double>), bind its folded value as
 * a constexpr global `cflatName`. A class-typed const object (std::chrono::February, std::nullopt,
 * a tag object) binds as the real C++ object instead: its class is requested, and header-owned
 * storage is emitted by the request's definitions stage. Lazy, one request per name, disk-cached
 * like a type request.
 */
/*
 * A bare name nothing else resolved. After `#include <climits>` C++ sees every macro the
 * preprocessor defined, but an import binds only the macros of its own (in-scope) headers, and a
 * libc++ header binds nothing at import. So ask each import group's TU - the one its requests
 * parse anyway, never a second one - for an object-like macro of that name defined in a system
 * header, fold it with a one-line probe chunk, and cache the answer (or its absence) per group so
 * a warm compile parses nothing. Only reached once every CFlat and C++ lookup failed, so a
 * system macro never shadows a CFlat identifier or a C++ declaration.
 */
// An object-like system macro that names an lvalue (`errno` is `(*__error())`): a generated
// wrapper returns its address, and every use reads or writes through it, as C++ does.
static const std::string kCxxLvalueMacroMarker = "\x1f" "CFLAT_LVALUE_MACRO";
// A function-like system macro (`assert`): bound at its call through a generated wrapper.
static const std::string kCxxFunctionMacroMarker = "\x1f" "CFLAT_FUNCTION_MACRO";
static const std::string kCxxImportedFunctionMacroMarker = "\x1f" "CFLAT_IMPORTED_FUNCTION_MACRO";

bool LLVMBackend::BindCxxLvalueMacro(const CxxRequestGroup& group, const std::string& name,
                                     const std::string& file)
{
        cppInteropUsed_ = true;
        const std::string wrapperName = "__cflat_mref_" + name;
        const std::string source = "extern \"C\" __attribute__((weak)) auto* " + wrapperName
            + "() noexcept { return &(" + name + "); }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "MACRO_LVALUE", signature,
                                        error)
            || !signature.params.empty() || !signature.ret.Pointer
            || signature.ret.IsFunctionPointer || signature.ret.TypeName.empty())
        {
            if (verbose)
                std::cout << std::format("[verbose] C++ system macro '{}' is no lvalue: {}\n", name,
                                         error);
            return false;
        }
        signature.name = wrapperName;
        RegisterCSignatures({ signature }, file.empty() ? group.headers.front() : file);
        if (GetFunction(wrapperName) == nullptr) return false;
        CxxLvalueMacro bound;
        bound.wrapper = wrapperName;
        bound.type = signature.ret;
        if (bound.type.ElemPointer) bound.type.ElemPointer = false;
        else bound.type.Pointer = false;
        cxxLvalueMacros_[name] = std::move(bound);
        return true;
}

/*
 * A call of a function-like macro whose replacement list names no parameter: C++ evaluates none
 * of its arguments, so the call site evaluates none either and this wrapper invokes the macro
 * with `argc` placeholder arguments in its owner group. Returns the wrapper's name, or empty.
 */
std::string LLVMBackend::RequestCxxArgumentFreeMacroCall(const std::string& name, size_t argc,
                                                         std::string& error)
{
        std::string wrapperName = std::format("__cflat_mcall_{}_{}", name, argc);
        if (GetFunction(wrapperName) != nullptr) return wrapperName;
        auto owner = cxxFunctionOwnerGroup_.find(name);
        if (owner == cxxFunctionOwnerGroup_.end() || owner->second >= cxxImportGroups_.size())
        {
            error = std::format("C++ macro '{}' has no import group", name);
            return {};
        }
        CxxRequestGroup group = MakeCxxRequestGroup(owner->second, {});
        std::string call = name + "(";
        for (size_t i = 0; i < argc; ++i) call += i == 0 ? "0" : ", 0";
        call += ")";
        const std::string source = "extern \"C\" __attribute__((weak)) decltype(auto) " + wrapperName
            + "() noexcept(noexcept(" + call + ")) { return " + call + "; }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "MACRO_NOARG", signature, error))
        {
            error = std::format("C++ macro '{}' cannot be called with these arguments (clang: {})",
                                name, FirstCxxErrorLine(error));
            return {};
        }
        signature.name = wrapperName;
        RegisterCSignatures({ signature }, group.headers.front());
        return GetFunction(wrapperName) != nullptr ? wrapperName : std::string();
}

bool LLVMBackend::IsCxxMacroFunctionTemplate(const std::string& name) const
{
        auto templates = gts.genericFunctionTemplates.find(name);
        if (templates == gts.genericFunctionTemplates.end() || templates->second.empty()) return false;
        return std::all_of(templates->second.begin(), templates->second.end(), [&](auto* context) {
            return cxxMacroTemplateContexts_.count(context) != 0;
        });
}

bool LLVMBackend::TryGetCxxMacroExpansionNullZero(const std::string& name,
                                                   const std::string& invocation,
                                                   CMacroEntry& out)
{
        if (!IsImportedCxxFunctionMacro(name) || invocation.empty()) return false;
        auto owner = cxxFunctionOwnerGroup_.find(name);
        if (owner == cxxFunctionOwnerGroup_.end() || owner->second >= cxxImportGroups_.size())
            return false;

        const CxxRequestGroup group = MakeCxxRequestGroup(owner->second, {});
        const std::string memoryKey = std::to_string(owner->second) + "\x1f" + name
            + "\x1f" + invocation;
        if (auto cached = cxxMacroExpansionZeroCache_.find(memoryKey);
            cached != cxxMacroExpansionZeroCache_.end())
        {
            out.name = name;
            out.intTypeName = cached->second.second;
            out.isIntegerLiteralZero = cached->second.first;
            out.isIntegerLiteralToken = cached->second.first;
            return cached->second.first;
        }

        const std::string source = "static const __auto_type __cflat_macro_0_call = "
            + invocation + ";\n";
        const std::vector<std::string> args = BuildCxxRequestClangArgs(group);
        const std::string cacheSource = BuildCxxRequestIncludes(group) + source;
        const std::string cacheKey = CxxTypeRequestCacheKey(
            group, "|function-macro-expansion|" + name + "|" + invocation,
            cacheSource, args, /*emitDefinitions*/ false) + "|MACROEXP";

        CFileSigCacheEntry cachedEntry;
        std::string missReason;
        if (TryLoadCxxTypeRequestCache(group, cacheKey, /*emitDefinitions*/ false,
                                       cachedEntry, missReason, /*allowDisk*/ true)
            && cachedEntry.macros.size() == 1 && cachedEntry.macros.front().name == name)
        {
            out = cachedEntry.macros.front();
            const bool isZero = out.isIntegerLiteralZero && out.isIntegerLiteralToken;
            cxxMacroExpansionZeroCache_.emplace(memoryKey,
                std::pair{ isZero, out.intTypeName });
            if (verbose)
                std::cout << std::format("[verbose] C++ macro expansion cache hit '{}': {}\n",
                    name, isZero ? "integer literal zero" : "not integer literal zero");
            return isZero;
        }

        cflat_cinterop::CxxMacroProbe probe;
        probe.name = name;
        probe.file = group.headers.empty() ? std::string{} : group.headers.front();
        cflat_cinterop::ExtractRequest req;
        req.mainFileName = "cflat_cpp_macro_expansion.cpp";
        req.cxxMode = true;
        req.cxxImportGroupKey = CxxIncrementalGroupKey(group);
        req.args = args;
        req.verbose = verbose;
        req.cxxMacroProbes = { probe };
        req.cxxWrapperBatch = true;
        req.emitDefinitions = false;
        req.demandOnlyDefinitions = false;
        req.assumeInlineDefinitions = true;
        req.skipFunctionBodies = true;
        req.requireInScope = false;

        CMacroEntry result;
        result.name = name;
        result.file = probe.file;
        std::string error;
        CxxIncrementalGroup* incremental = GetCxxIncrementalGroup(group, error);
        cflat_cinterop::ExtractResult raw;
        const bool parsed = incremental != nullptr
            && incremental->ParseRequest(req, source, raw, error);
        if (parsed && raw.macros.size() == 1)
            ClassifyRawMacro(raw.macros.front(), result, /*cxxBoundary*/ true);

        const bool isZero = result.isIntegerLiteralZero && result.isIntegerLiteralToken;
        CFileSigCacheEntry stored;
        stored.macros.push_back(result);
        StoreCxxTypeRequestCache(group, cacheKey, /*emitDefinitions*/ false,
                                 std::move(stored), /*allowDisk*/ true, nullptr);
        cxxMacroExpansionZeroCache_.emplace(memoryKey,
            std::pair{ isZero, result.intTypeName });
        out = std::move(result);
        if (verbose)
            std::cout << std::format("[verbose] C++ macro expansion probe '{}': {}\n",
                name, isZero ? "integer literal zero" : "not integer literal zero");
        return isZero;
}

bool LLVMBackend::IsCFlatVariableBinding(const std::string& name)
{
        // Same lookup order as the postfix path: locals and parameters, then implicit-this fields,
        // then globals. A global that is only a bound C++ macro is not a CFlat binding.
        if (ScopedLocalOrArgumentStorage(name) != nullptr) return true;
        if (FunctionArgumentValue(name) != nullptr) return true;
        if (HasMemberVariable(name)) return true;
        // A bare name inside `namespace a.b` also binds a.b.name and a.name.
        for (std::string ns = currentNamespace_; !ns.empty();)
        {
            const std::string qualified = ns + "." + name;
            if (GlobalVariableStorage(qualified) != nullptr && !IsCxxMacroGlobalName(qualified))
                return true;
            const size_t dot = ns.rfind('.');
            ns = dot == std::string::npos ? std::string() : ns.substr(0, dot);
        }
        return GlobalVariableStorage(name) != nullptr && !IsCxxMacroGlobalName(name);
}

const std::vector<LLVMBackend::FunctionSymbol>* LLVMBackend::FindCFlatCallCandidates(
    const std::string& name) const
{
        for (std::string ns = currentNamespace_; !ns.empty();)
        {
            auto it = functionTable.find(ns + "." + name);
            if (it != functionTable.end() && !it->second.empty()) return &it->second;
            const size_t dot = ns.rfind('.');
            ns = dot == std::string::npos ? std::string() : ns.substr(0, dot);
        }
        auto it = functionTable.find(name);
        return it == functionTable.end() || it->second.empty() ? nullptr : &it->second;
}

bool LLVMBackend::ParameterMayTakeNullConstant(const TypeAndValue& parameter)
{
        if (parameter.Pointer || parameter.ElemPointer || parameter.PointerDepth > 0
            || parameter.IsFunctionPointer || parameter.IsCxxRefToPointer || parameter.IsCxxNullptrT
            || parameter.IsInterface || parameter.IsInterfacePointer || parameter.IsArrayView
            || !parameter.Rare.get().ConstInnerDimensions.empty())
            return true;
        static const std::unordered_set<std::string> kArithmetic = {
            "bool", "char", "signed char", "unsigned char", "short", "unsigned short",
            "int", "unsigned", "unsigned int", "long", "unsigned long", "long long",
            "unsigned long long", "float", "double",
        };
        return kArithmetic.count(parameter.TypeName) == 0;
}

bool LLVMBackend::TryBindCxxSystemMacro(const std::string& name)
{
        if (!HasCxxImportGroup() || name.empty() || name.starts_with("__cflat")) return false;
        if (!std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isalnum(c) != 0 || c == '_'; })
            || std::isdigit((unsigned char)name.front()) != 0)
            return false;
        // True only for the call that binds it, so a caller's retry cannot loop.
        if (GlobalVariableStorage(name) != nullptr) return false;
        if (!cxxSystemMacroLookups_.insert(name).second) return false;
        struct Candidate
        {
            CxxRequestGroup group;
            std::string key;
            size_t primary = 0;
            bool live = false;
        };
        std::vector<Candidate> pending;
        std::optional<Candidate> hit;
        std::vector<Candidate> refusedHere;
        uint64_t lookupHash = 14695981039346656037ULL;
        CMacroEntry hitEntry;
        std::vector<CFunctionMacroEntry> hitFunctionMacros;
        /*
         * Every group's stored answer is loaded, not just up to the first hit: a load notes its
         * entry in the group's demand-companion key, so a warm compile must note exactly what
         * the cold one stored or that companion misses and its group is re-parsed.
         */
        for (size_t index = 0; index < cxxImportGroups_.size(); ++index)
        {
            Candidate c;
            c.primary = index;
            c.group = MakeCxxRequestGroup(index, {});
            c.key = CxxTypeRequestCacheKey(c.group, "|system-macro|" + name,
                                           BuildCxxRequestIncludes(c.group),
                                           BuildCxxRequestClangArgs(c.group), false)
                + "|MACRO";
            for (unsigned char byte : c.key + "\n")
            {
                lookupHash ^= byte;
                lookupHash *= 1099511628211ULL;
            }
            CFileSigCacheEntry entry;
            std::string miss;
            if (TryLoadCxxTypeRequestCache(c.group, c.key, /*emitDefinitions*/ false, entry, miss,
                                           /*allowDisk*/ true)
                && entry.macros.size() == 1)
            {
                if (entry.macros.front().name == name && !hit.has_value())
                {
                    hitEntry = entry.macros.front();
                    hitFunctionMacros = entry.funcMacros;
                    hit = std::move(c);
                }
                // value 1: found there but not bindable; terminal only for the lookup that stopped.
                if (entry.macros.front().name == kNegativeCxxRequestMarker
                    && entry.macros.front().value == 1)
                    refusedHere.push_back(c);
                continue;   // a hit, or a remembered absence or refusal
            }
            c.live = cxxIncrementalGroups_.count(CxxIncrementalGroupKey(c.group)) != 0;
            pending.push_back(std::move(c));
        }
        /*
         * A refusal ends the lookup only for the import set whose cold lookup stopped there (its
         * ordered group keys name the verdict), ahead of a hit another set stored later. Any other
         * set reads the refusing group as an absence.
         */
        auto lookupKey = [&](const Candidate& c) {
            return c.key + std::format("|LOOKUP{:016x}", lookupHash);
        };
        for (const Candidate& c : refusedHere)
        {
            CFileSigCacheEntry entry;
            std::string miss;
            if (TryLoadCxxTypeRequestCache(c.group, lookupKey(c), /*emitDefinitions*/ false, entry,
                                           miss, /*allowDisk*/ true)
                && entry.macros.size() == 1
                && entry.macros.front().name == kNegativeCxxRequestMarker)
                return false;
        }
        if (hit.has_value())
        {
            if (hitEntry.aliasTarget == kCxxLvalueMacroMarker)
                return BindCxxLvalueMacro(hit->group, name, hitEntry.file);
            if (hitEntry.aliasTarget == kCxxFunctionMacroMarker
                || hitEntry.aliasTarget == kCxxImportedFunctionMacroMarker)
            {
                cxxFunctionOwnerGroup_[name] = hit->primary;
                if (hitEntry.aliasTarget == kCxxImportedFunctionMacroMarker)
                {
                    importedCxxFunctionMacros_.insert(name);
                    auto macro = std::find_if(hitFunctionMacros.begin(), hitFunctionMacros.end(),
                        [&](const CFunctionMacroEntry& entry) { return entry.name == name; });
                    bool hasTranslatedTemplate = false;
                    if (macro != hitFunctionMacros.end())
                    {
                        RegisterCFunctionMacros({ *macro }, macro->file);
                        ProcessPendingMacroSources();
                        hasTranslatedTemplate = gts.genericFunctionTemplates.count(name) != 0;
                    }
                    if (hasTranslatedTemplate) cxxFunctionMacros_.erase(name);
                    else cxxFunctionMacros_.insert(name);
                    if (hitEntry.value == 1 && !hasTranslatedTemplate)
                        cxxArgumentFreeMacros_.insert(name);
                }
                else
                {
                    auto macro = std::find_if(hitFunctionMacros.begin(), hitFunctionMacros.end(),
                        [&](const CFunctionMacroEntry& entry) { return entry.name == name; });
                    if (macro != hitFunctionMacros.end()) cMacroDefs_.insert_or_assign(name, *macro);
                    cxxFunctionMacros_.insert(name);
                    if (hitEntry.value == 1) cxxArgumentFreeMacros_.insert(name);
                }
                return true;
            }
            RegisterCMacros({ hitEntry });
            cxxConstantMacroNames_.insert(name);
            cxxConstantMacroOwnerGroup_[name] = hit->primary;
            return GlobalVariableStorage(name) != nullptr;
        }
        if (pending.empty() || !UseCxxIncrementalRequests()) return false;
        // A live TU answers without a parse; the others only when it does not.
        std::stable_partition(pending.begin(), pending.end(),
                              [](const Candidate& c) { return c.live; });
        for (const Candidate& c : pending)
        {
            auto remember = [&](CMacroEntry entry) {
                CFileSigCacheEntry stored;
                stored.macros.push_back(std::move(entry));
                StoreCxxTypeRequestCache(c.group, c.key, /*emitDefinitions*/ false,
                                         std::move(stored), /*allowDisk*/ true, nullptr);
            };
            auto rememberAbsent = [&](bool refused = false) {
                CMacroEntry marker;
                marker.name = kNegativeCxxRequestMarker;
                marker.value = refused ? 1 : 0;
                remember(std::move(marker));
            };
            std::string error;
            if (verbose)
                std::cout << std::format("[verbose] C++ system macro lookup '{}' in group '{}' ({})\n",
                                         name, c.group.label, c.live ? "live" : "new parse");
            CxxIncrementalGroup* incremental = GetCxxIncrementalGroup(c.group, error);
            if (incremental == nullptr) continue;
            CxxIncrementalGroup::MacroLookup found;
            if (!incremental->LookupMacro(name, found))
            {
                rememberAbsent();
                continue;
            }
            if (found.functionLike && !found.systemHeader)
            {
                const bool usesParameter = [&] {
                    std::vector<std::string> params = found.params;
                    if (found.variadic) params.push_back("__VA_ARGS__");
                    size_t start = 0;
                    while (start < found.body.size())
                    {
                        size_t end = found.body.find(' ', start);
                        if (end == std::string::npos) end = found.body.size();
                        const std::string token = found.body.substr(start, end - start);
                        if (std::find(params.begin(), params.end(), token) != params.end())
                            return true;
                        start = end + 1;
                    }
                    return false;
                }();
                CFunctionMacroEntry imported;
                imported.name = name;
                imported.params = found.params;
                imported.variadic = found.variadic;
                imported.body = found.body;
                imported.file = found.file;
                imported.line = found.line;
                imported.col = found.col;
                RegisterCFunctionMacros({ imported }, found.file);
                ProcessPendingMacroSources();
                const bool hasTranslatedTemplate = gts.genericFunctionTemplates.count(name) != 0;
                CMacroEntry marker;
                marker.name = name;
                marker.aliasTarget = kCxxImportedFunctionMacroMarker;
                marker.file = found.file;
                marker.value = usesParameter ? 0 : 1;
                CFileSigCacheEntry stored;
                stored.macros.push_back(std::move(marker));
                stored.funcMacros.push_back(imported);
                StoreCxxTypeRequestCache(c.group, c.key, /*emitDefinitions*/ false,
                                         std::move(stored), /*allowDisk*/ true, nullptr);
                if (hasTranslatedTemplate) cxxFunctionMacros_.erase(name);
                else cxxFunctionMacros_.insert(name);
                importedCxxFunctionMacros_.insert(name);
                cxxFunctionOwnerGroup_[name] = c.primary;
                if (!usesParameter && !hasTranslatedTemplate) cxxArgumentFreeMacros_.insert(name);
                return true;
            }
            if (found.functionLike)
            {
                // Its arguments' types are known only at the call: RequestCxxFreeFunction binds it.
                // A replacement list naming no parameter (assert under NDEBUG is `((void)0)`)
                // evaluates no argument, so its call must not evaluate them either.
                const bool usesParameter = [&] {
                    std::vector<std::string> params = found.params;
                    if (found.variadic) params.push_back("__VA_ARGS__");
                    size_t start = 0;
                    while (start < found.body.size())
                    {
                        size_t end = found.body.find(' ', start);
                        if (end == std::string::npos) end = found.body.size();
                        const std::string token = found.body.substr(start, end - start);
                        if (std::find(params.begin(), params.end(), token) != params.end())
                            return true;
                        start = end + 1;
                    }
                    return false;
                }();
                CMacroEntry marker;
                marker.name = name;
                marker.aliasTarget = kCxxFunctionMacroMarker;
                marker.file = found.file;
                marker.value = usesParameter ? 0 : 1;
                CFileSigCacheEntry stored;
                stored.macros.push_back(std::move(marker));
                // Its arguments are evaluated at the call, so the call checks them against the body.
                if (usesParameter && !found.variadic)
                {
                    CFunctionMacroEntry def;
                    def.name = name;
                    def.params = found.params;
                    def.body = found.body;
                    def.file = found.file;
                    def.line = found.line;
                    def.col = found.col;
                    cMacroDefs_.insert_or_assign(name, def);
                    stored.funcMacros.push_back(std::move(def));
                }
                StoreCxxTypeRequestCache(c.group, c.key, /*emitDefinitions*/ false,
                                         std::move(stored), /*allowDisk*/ true, nullptr);
                cxxFunctionMacros_.insert(name);
                cxxFunctionOwnerGroup_[name] = c.primary;
                if (!usesParameter) cxxArgumentFreeMacros_.insert(name);
                return true;
            }
            cflat_cinterop::CxxMacroProbe probe;
            probe.name = name;
            probe.file = found.file;
            probe.line = found.line;
            probe.col = found.col;
            cflat_cinterop::ExtractRequest req;
            req.mainFileName = "cflat_cpp_macro_probe.cpp";
            req.cxxMode = true;
            req.cxxImportGroupKey = CxxIncrementalGroupKey(c.group);
            req.args = BuildCxxRequestClangArgs(c.group);
            req.verbose = verbose;
            req.cxxMacroProbes = { probe };
            req.cxxWrapperBatch = true;
            req.emitDefinitions = false;
            req.demandOnlyDefinitions = false;
            req.assumeInlineDefinitions = true;
            req.skipFunctionBodies = true;
            req.wantMacros = false;
            req.requireInScope = false;
            const std::string source =
                "static const __auto_type __cflat_macro_0_" + name + " = " + name + ";\n";
            cflat_cinterop::ExtractResult raw;
            CMacroEntry entry;
            const bool folded = incremental->ParseRequest(req, source, raw, error)
                && raw.macros.size() == 1 && ClassifyRawMacro(raw.macros.front(), entry, true)
                && entry.aliasTarget.empty();
            if (verbose)
                std::cout << std::format("[verbose] C++ system macro '{}' ({}:{}): {}\n", name,
                                         found.file, found.line,
                                         folded ? "bound" : "did not fold to a constant");
            if (!folded)
            {
                // `errno` is no constant but an lvalue: bind it through `&(errno)`.
                if (BindCxxLvalueMacro(c.group, name, found.file))
                {
                    CMacroEntry marker;
                    marker.name = name;
                    marker.aliasTarget = kCxxLvalueMacroMarker;
                    marker.file = found.file;
                    remember(std::move(marker));
                    return true;
                }
                // Found but not bindable: the lookup ends here, so a warm compile must end here too.
                rememberAbsent(/*refused*/ true);
                CMacroEntry verdict;
                verdict.name = kNegativeCxxRequestMarker;
                verdict.value = 1;
                CFileSigCacheEntry stored;
                stored.macros.push_back(std::move(verdict));
                StoreCxxTypeRequestCache(c.group, lookupKey(c), /*emitDefinitions*/ false,
                                         std::move(stored), /*allowDisk*/ true, nullptr);
                return false;
            }
            entry.name = name;
            remember(entry);
            RegisterCMacros({ entry });
            return GlobalVariableStorage(name) != nullptr;
        }
        return false;
}

bool LLVMBackend::TryBindCHeaderMacro(const std::string& name)
{
        const size_t oldGroupCount = cxxImportGroups_.size();
        auto addDefineName = [](const std::string& define, std::unordered_set<std::string>& names) {
            std::string_view text = define;
            if (text.starts_with("-D")) text.remove_prefix(2);
            size_t end = 0;
            while (end < text.size()
                   && (std::isalnum(static_cast<unsigned char>(text[end])) || text[end] == '_'))
                ++end;
            if (end != 0 && (std::isalpha(static_cast<unsigned char>(text.front()))
                             || text.front() == '_'))
                names.emplace(text.substr(0, end));
        };
        for (CHeaderMacroGroup& group : cHeaderMacroGroups_)
        {
            if (!group.macroNamesScanned)
            {
                group.macroNamesScanned = true;
                for (const std::string& define : cDefines_) addDefineName(define, group.macroNames);
                for (const std::string& define : group.defines) addDefineName(define, group.macroNames);
                for (const std::string& path : group.dependencyFiles)
                {
                    std::ifstream input(path);
                    std::string line;
                    while (std::getline(input, line))
                    {
                        size_t at = line.find_first_not_of(" \t\r");
                        if (at == std::string::npos || line[at++] != '#') continue;
                        at = line.find_first_not_of(" \t", at);
                        if (at == std::string::npos || line.compare(at, 6, "define") != 0) continue;
                        at += 6;
                        if (at < line.size()
                            && !std::isspace(static_cast<unsigned char>(line[at]))) continue;
                        at = line.find_first_not_of(" \t", at);
                        if (at == std::string::npos
                            || (!std::isalpha(static_cast<unsigned char>(line[at]))
                                && line[at] != '_')) continue;
                        size_t end = at + 1;
                        while (end < line.size()
                               && (std::isalnum(static_cast<unsigned char>(line[end]))
                                   || line[end] == '_'))
                            ++end;
                        group.macroNames.emplace(line.substr(at, end - at));
                    }
                }
            }
            if (group.macroNames.count(name) != 0)
                FindOrAddCxxImportGroup(group.headers, group.defines);
        }
        if (cxxImportGroups_.size() == oldGroupCount) return false;

        // The first lookup cached misses for the C++ import groups already present. Replay them
        // from cache while asking the newly added C-header groups for this one unresolved name.
        cxxSystemMacroLookups_.erase(name);
        return TryBindCxxSystemMacro(name);
}

bool LLVMBackend::TryBindCxxNamespaceConstant(const std::string& cflatName,
                                              const std::string& baseName,
                                              const std::vector<std::string>& typeArgs,
                                              bool* notConstant, bool memoizeMiss)
{
        if (notConstant != nullptr) *notConstant = false;
        if (!HasCxxImportGroup() || cflatName.empty() || baseName.empty()) return false;
        if (GlobalVariableStorage(cflatName) != nullptr) return true;
        if (auto seen = cxxForeignRequests_.find(cflatName); seen != cxxForeignRequests_.end())
        {
            if (notConstant != nullptr) *notConstant = cxxNotConstantVariables_.count(cflatName) != 0;
            return false;
        }
        std::string cxxBase = baseName;
        for (size_t pos = 0; (pos = cxxBase.find('.', pos)) != std::string::npos; pos += 2)
            cxxBase.replace(pos, 1, "::");
        std::string cxxVariable = cxxBase;
        if (!typeArgs.empty())
        {
            cxxVariable += "<";
            for (size_t i = 0; i < typeArgs.size(); ++i)
            {
                std::string arg;
                if (!CxxSpellingForCflatType(typeArgs[i], arg)) return false;
                cxxVariable += (i ? ", " : "") + arg;
            }
            cxxVariable += ">";
        }
        std::string error;
        const bool bound = RequestCxxTypeInOwningGroup(cxxBase, cflatName,
                                                       "decltype(" + cxxVariable + ")", {}, error);
        if (verbose && !bound)
            std::cout << std::format("[verbose]   C++ namespace constant '{}' not bound: {}\n",
                                     cxxVariable, error);
        cxxTypeOwnerGroup_.erase(cflatName);
        cxxTypeOwnerDependencyGroups_.erase(cflatName);
        // A multi-group miss memoizes the decltype probe's refusal under cflatName.
        if (!bound && !memoizeMiss && cxxNotConstantVariables_.count(cflatName) == 0)
            cxxForeignRequests_.erase(cflatName);
        if (notConstant != nullptr) *notConstant = cxxNotConstantVariables_.count(cflatName) != 0;
        return bound && GlobalVariableStorage(cflatName) != nullptr;
}

bool LLVMBackend::IsCxxNamespaceClassObject(const std::string& qualifiedName)
{
        const size_t dot = qualifiedName.rfind('.');
        if (dot == std::string::npos || dot == 0 || !HasCxxImportGroup()) return false;
        if (GlobalVariableStorage(qualifiedName) != nullptr)
        {
            const auto global = GetGlobalVariableNV(qualifiedName);
            return !global.TypeAndValue.Pointer && IsDataStructure(global.TypeAndValue.TypeName);
        }
        // Cache the class-or-object decision per name; repeated member uses should not re-request it.
        if (!cxxNamespaceObjectProbed_.insert(qualifiedName).second) return false;
        std::string cxxError;
        TryRequestCxxType(qualifiedName, {}, qualifiedName, cxxError);
        if (IsDataStructure(qualifiedName)
            || IsDataStructure(ResolveTypeAlias(qualifiedName))) return false;

        // A failed type request shares memo keys (plain + per-group) with the object request.
        std::vector<std::pair<std::string, std::string>> failedTypeRequests;
        const std::string groupPrefix = qualifiedName + "|G";
        for (auto it = cxxForeignRequests_.begin(); it != cxxForeignRequests_.end(); )
            if (!it->second.empty()
                && (it->first == qualifiedName || it->first.starts_with(groupPrefix)))
            {
                failedTypeRequests.emplace_back(it->first, it->second);
                it = cxxForeignRequests_.erase(it);
            }
            else
                ++it;
        if (!TryBindCxxNamespaceConstant(qualifiedName, qualifiedName, {}))
        {
            for (auto& [key, why] : failedTypeRequests)
                if (cxxForeignRequests_.count(key) == 0 || key == qualifiedName)
                    cxxForeignRequests_[key] = std::move(why);
            return false;
        }
        const auto global = GetGlobalVariableNV(qualifiedName);
        return global.Storage != nullptr && !global.TypeAndValue.Pointer
            && IsDataStructure(global.TypeAndValue.TypeName);
}

bool LLVMBackend::DecodeCxxIncompleteTemplateError(const std::string& error,
                                                    std::string& spelling,
                                                    std::string& typeName,
                                                    bool* refusedEarlier) const
{
        constexpr std::string_view current = "\x1f" "CFLAT_INCOMPLETE_CPP_TEMPLATE" "\x1f";
        constexpr std::string_view earlier = "\x1f" "CFLAT_REFUSED_INCOMPLETE_CPP_TEMPLATE" "\x1f";
        const bool isEarlier = error.starts_with(earlier);
        if (!isEarlier && !error.starts_with(current)) return false;
        if (refusedEarlier != nullptr) *refusedEarlier = isEarlier;
        const std::string_view marker = isEarlier ? earlier : current;
        const size_t split = error.find('\n', marker.size());
        if (split == std::string::npos) return false;
        spelling = error.substr(marker.size(), split - marker.size());
        typeName = error.substr(split + 1);
        return !spelling.empty() && !typeName.empty();
}

bool LLVMBackend::CxxTemplateDefineMismatch(const std::string& cxxBase,
                                           const std::string& spelling,
                                           const std::string& cflatName,
                                           size_t ownerGroup,
                                           const std::vector<size_t>& deps,
                                           std::string& error)
{
        if (ownerGroup >= cxxImportGroups_.size()) return false;
        auto normalized = [](std::string name) {
            size_t pos = 0;
            while ((pos = name.find('.', pos)) != std::string::npos)
            { name.replace(pos, 1, "::"); pos += 2; }
            return name;
        };
        auto specializesName = [&](const CxxImportGroup& group) {
            return std::any_of(group.specializedTemplates.begin(), group.specializedTemplates.end(),
                [&](const std::string& entry) {
                    return normalized(entry) == cxxBase;
                });
        };
        auto publishes = [&](const CxxImportGroup& group) {
            return std::any_of(group.publishedNames.begin(), group.publishedNames.end(),
                [&](const std::string& name) { return normalized(name) == cxxBase; });
        };
        const auto& owner = cxxImportGroups_[ownerGroup];
        // Common path: no group with other defines, or nobody specializes this template.
        if (std::none_of(cxxImportGroups_.begin(), cxxImportGroups_.end(),
                [&](const CxxImportGroup& group) { return group.defines != owner.defines; })
            || std::none_of(cxxImportGroups_.begin(), cxxImportGroups_.end(), specializesName))
            return false;
        bool ownerSpecialized = false;
        size_t ownerLayoutGroup = ownerGroup;
        for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
        {
            if (cxxImportGroups_[i].defines != owner.defines || !publishes(cxxImportGroups_[i]))
                continue;
            if (specializesName(cxxImportGroups_[i]))
            {
                ownerSpecialized = true;
                ownerLayoutGroup = i;
                break;
            }
        }

        auto describeGroup = [](const CxxImportGroup& group) {
            std::string headers;
            for (const std::string& header : group.headers)
                headers += (headers.empty() ? "" : ", ") + std::filesystem::path(header).filename().string();
            std::string defines;
            for (const std::string& define : group.defines)
                defines += (defines.empty() ? "" : ", ") + define;
            return std::format("'{}' (defines: {})", headers.empty() ? "<unknown>" : headers,
                               defines.empty() ? "none" : defines);
        };

        for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
        {
            const auto& other = cxxImportGroups_[i];
            if (other.defines == owner.defines || !publishes(other))
                continue;
            if (!ownerSpecialized && !specializesName(other)) continue;

            auto requestLayout = [&](size_t primary, cflat_cinterop::RawRecord& record) {
                std::vector<size_t> groupDeps = deps;
                for (size_t group = 0; group < cxxImportGroups_.size(); ++group)
                    if (cxxImportGroups_[group].defines == cxxImportGroups_[primary].defines
                        && specializesName(cxxImportGroups_[group]))
                        groupDeps.push_back(group);
                CxxRequestGroup requestGroup = MakeCxxRequestGroup(primary, groupDeps);
                CxxRequestItem item;
                item.cflatName = cflatName;
                item.cxxSpelling = spelling;
                item.needDefinitions = false;
                item.explicitInstantiation = false;
                cflat_cinterop::ExtractResult raw;
                std::string requestError;
                if (requestGroup.headers.empty()
                    || !RunCxxTypeRequests(requestGroup, { item }, {}, false, raw, requestError))
                    return false;
                auto found = std::find_if(raw.records.begin(), raw.records.end(),
                    [&](const cflat_cinterop::RawRecord& candidate) {
                        return candidate.name == cflat_cinterop::StripCxxImportCollisionKeys(cflatName);
                    });
                if (found == raw.records.end()) return false;
                record = *found;
                return true;
            };
            cflat_cinterop::RawRecord ownerRecord;
            cflat_cinterop::RawRecord otherRecord;
            if (!requestLayout(ownerLayoutGroup, ownerRecord) || !requestLayout(i, otherRecord))
                continue;
            auto sameLayout = [](const cflat_cinterop::RawRecord& left,
                                 const cflat_cinterop::RawRecord& right) {
                if (left.sizeBytes != right.sizeBytes || left.alignBytes != right.alignBytes
                    || left.fields.size() != right.fields.size()) return false;
                for (size_t field = 0; field < left.fields.size(); ++field)
                    if (left.fields[field].offsetBytes != right.fields[field].offsetBytes
                        || left.fields[field].sizeBytes != right.fields[field].sizeBytes
                        || left.fields[field].alignBytes != right.fields[field].alignBytes
                        || left.fields[field].bitOffset != right.fields[field].bitOffset
                        || left.fields[field].ctype != right.fields[field].ctype)
                        return false;
                return true;
            };
            if (sameLayout(ownerRecord, otherRecord)) continue;
            error = std::format("C++ template instantiation '{}' has different layouts across "
                                "import groups {} and {}; using both violates the C++ ODR",
                                spelling, describeGroup(cxxImportGroups_[ownerLayoutGroup]),
                                describeGroup(other));
            return true;
        }
        return false;
}

/*
 * Owning import groups of every C++ class named ANYWHERE in a requested spelling. A nested
 * specialization (`std::vector<std::shared_ptr<user::C>>`) is owned by the group of its OUTER
 * template, so only this recursive union brings `user::C`'s own header into the outer request.
 */
void LLVMBackend::CollectCxxTypeOwnerGroups(const std::string& cflatTypeName,
                                            std::vector<size_t>& groups,
                                            std::unordered_set<std::string>& visited) const
{
        std::string type = cflatTypeName;
        while (!type.empty() && (type.back() == '*' || type.back() == ' ')) type.pop_back();
        if (type.empty() || !visited.insert(type).second) return;
        auto addGroup = [&](size_t group) {
            if (group < cxxImportGroups_.size() && !cxxImportGroups_[group].headers.empty()
                && std::find(groups.begin(), groups.end(), group) == groups.end())
                groups.push_back(group);
        };
        if (auto owner = cxxTypeOwnerGroup_.find(type); owner != cxxTypeOwnerGroup_.end())
        {
            addGroup(owner->second);
            // The groups the owning request compiled against: its body may name their declarations.
            if (auto deps = cxxTypeOwnerDependencyGroups_.find(type);
                deps != cxxTypeOwnerDependencyGroups_.end())
                for (size_t dep : deps->second) addGroup(dep);
        }
        TypeSpelling parsed;
        if (!DemangleType(*this, type, parsed)) return;
        // A POINTER or VIEW argument mangles as a PREFIX ('.p$nest.Cell'), and no group owns that
        // key: the owning group is recorded for the POINTEE, so visit it with the prefix removed.
        if (parsed.pointerDepth > 0 || parsed.view)
        {
            TypeSpelling pointee = parsed;
            pointee.pointerDepth = 0;
            pointee.view = false;
            const std::string pointeeName = MangleType(*this, pointee);
            if (pointeeName != type)
            {
                CollectCxxTypeOwnerGroups(pointeeName, groups, visited);
                return;
            }
        }
        if (parsed.args.empty()) return;
        CollectCxxTypeOwnerGroups(parsed.base, groups, visited);
        for (const TypeSpelling& arg : parsed.args)
            CollectCxxTypeOwnerGroups(MangleType(*this, arg), groups, visited);
}

/*
 * The first nested class-typed component of a requested spelling that no import group owns - the
 * type a failed request is actually missing, as opposed to the outer template everyone can see.
 */
bool LLVMBackend::FirstUnownedCxxComponent(const std::string& cflatTypeName,
                                           std::string& outSpelling) const
{
        TypeSpelling parsed;
        if (!DemangleType(*this, cflatTypeName, parsed)) return false;
        for (const TypeSpelling& arg : parsed.args)
        {
            if (arg.value) continue;
            // A pointer or view argument mangles as a PREFIX ('.p$nest.Missing'), which is not
            // writable source: name the POINTEE class, the component a group has to declare.
            TypeSpelling pointee = arg;
            pointee.pointerDepth = 0;
            pointee.view = false;
            std::string name = MangleType(*this, pointee);
            while (!name.empty() && (name.back() == '*' || name.back() == ' ')) name.pop_back();
            if (name.empty()) continue;
            if (FirstUnownedCxxComponent(name, outSpelling)) return true;
            if (name.find('.') == std::string::npos) continue;
            if (cxxTypeOwnerGroup_.count(name) != 0 || IsCxxForeignTypeRegistered(name)
                || !ResolveEnumTypeName(name).empty())
                continue;
            if (!CxxSpellingForCflatType(name, outSpelling)) outSpelling = name;
            return true;
        }
        return false;
}

bool LLVMBackend::RequestCxxType(const std::string& baseName, const std::vector<std::string>& typeArgs,
                                 const std::string& cflatName, std::string& error,
                                 bool deferIncompleteCodegen)
{
        const bool completingShell = std::exchange(completingCxxOpaqueShell_, false);
        if (IsCxxForeignTypeRegistered(cflatName) && !cxxTentativeTypes_.count(cflatName)
            && !completingShell)
            return true;
        std::string spelling = baseName;
        size_t pos = 0;
        while ((pos = spelling.find('.', pos)) != std::string::npos)
        { spelling.replace(pos, 1, "::"); pos += 2; }
        std::string aliasUseKey = baseName + "\x1f";
        for (const std::string& arg : typeArgs)
            aliasUseKey += std::to_string(arg.size()) + ":" + arg;
        auto aliasUse = cxxAliasUseSpellings_.find(aliasUseKey);
        if (aliasUse != cxxAliasUseSpellings_.end())
            spelling = aliasUse->second;
        else if (!typeArgs.empty())
        {
            spelling += "<";
            for (size_t i = 0; i < typeArgs.size(); ++i)
            {
                if (i) spelling += ", ";
                std::string arg;
                if (!CxxTemplateArgSpellingForCflatType(typeArgs[i], arg))
                {
                    error = std::format("'{}' has no C++ spelling, so it cannot be a template "
                                        "argument of the C++ template '{}' - use a primitive, a "
                                        "pointer, or another C++ type", typeArgs[i], baseName);
                    return false;
                }
                spelling += arg;
            }
            // `vector<vector<int>>` needs no space in C++11 and later, but keep the closing pair
            // readable for the diagnostic.
            spelling += ">";
        }
        // Inside an import group's extraction (a signature, a member, a nested type) the group is
        // already fixed and the request must not escape it.
        std::string generatedTypeSource;
        std::set<size_t> generatedDependencyGroups;
        std::unordered_set<std::string> incompleteTypes;
        GeneratedCxxDefinitionsFor(typeArgs, generatedTypeSource, generatedDependencyGroups,
                                    incompleteTypes);
        /*
         * A refusal over an incomplete argument is keyed on the full specialization. clang keeps
         * the invalid instantiation in the live TU, so a use after the struct is defined cannot
         * bind either; it is refused naming the earlier cause instead of blaming the import.
         */
        const std::string incompleteKey = cflatName + "\x1f" "INCOMPLETE";
        if (auto it = cxxForeignRequests_.find(incompleteKey); it != cxxForeignRequests_.end())
        {
            if (!incompleteTypes.empty())
            {
                error = it->second;
                return false;
            }
            std::string refusedSpelling;
            std::string refusedType;
            DecodeCxxIncompleteTemplateError(it->second, refusedSpelling, refusedType);
            error = std::string("\x1f" "CFLAT_REFUSED_INCOMPLETE_CPP_TEMPLATE" "\x1f")
                + SpellType(*this, TypeAndValue{ .TypeName = cflatName }) + "\n"
                + SpellType(*this, TypeAndValue{ .TypeName = refusedType });
            return false;
        }
        auto rememberIncomplete = [&](bool ok) {
            std::string spelled, incompleteName;
            if (!ok && DecodeCxxIncompleteTemplateError(error, spelled, incompleteName))
                cxxForeignRequests_[incompleteKey] = error;
            return ok;
        };
        // An incomplete [cpp] struct argument is refused here, by instantiating every member.
        struct IncompleteSpellingScope
        {
            std::string& slot; std::string saved;
            ~IncompleteSpellingScope() { slot = std::move(saved); }
        } incompleteSpellingScope{ cxxIncompleteArgumentSpelling_, cxxIncompleteArgumentSpelling_ };
        const bool deferIncomplete = deferIncompleteCodegen && !incompleteTypes.empty();
        cxxIncompleteArgumentSpelling_ = incompleteTypes.empty() ? std::string() : spelling;
        if (activeCxxRequestGroup_ != nullptr)
        {
            const bool ok = RequestCxxForeignType(cflatName, spelling, error,
                                                   /*needDefinitions*/ true,
                                                   /*explicitInstantiation*/
                                                       !deferIncomplete,
                                                   /*tentative*/ !incompleteTypes.empty(),
                                                   /*extraSource*/ {}, generatedTypeSource,
                                                   /*persistOnSuccess*/ incompleteTypes.empty(),
                                                   /*ownershipProbe*/ false,
                                                   /*deferIncompleteCodegen*/ deferIncomplete);
            if (!ok && !incompleteTypes.empty() && baseName != "std.shared_ptr")
                error = std::string("\x1f" "CFLAT_INCOMPLETE_CPP_TEMPLATE" "\x1f") + spelling + "\n"
                    + *incompleteTypes.begin();
            return rememberIncomplete(ok);
        }

        // A type spelled by CFlat code: find the import that owns the template, and bring in the
        // groups that own its template arguments so `std.vector<std.string>` still has <string>.
        std::string cxxBase = baseName;
        size_t bpos = 0;
        while ((bpos = cxxBase.find('.', bpos)) != std::string::npos)
        { cxxBase.replace(bpos, 1, "::"); bpos += 2; }
        std::vector<size_t> deps;
        std::unordered_set<std::string> visitedArgs;
        for (const std::string& arg : typeArgs)
            CollectCxxTypeOwnerGroups(arg, deps, visitedArgs);
        for (size_t group : generatedDependencyGroups)
            if (std::find(deps.begin(), deps.end(), group) == deps.end()) deps.push_back(group);
        const bool ok = RequestCxxTypeInOwningGroup(cxxBase, cflatName, spelling, deps, error,
                                                     generatedTypeSource,
                                                     /*retryable*/ !incompleteTypes.empty(),
                                                     /*deferIncompleteCodegen*/
                                                         deferIncomplete);
        if (!ok && !incompleteTypes.empty() && baseName != "std.shared_ptr")
            error = std::string("\x1f" "CFLAT_INCOMPLETE_CPP_TEMPLATE" "\x1f") + spelling + "\n"
                + *incompleteTypes.begin();
        return rememberIncomplete(ok);
}

/*
 * Group resolution for a type CFlat code spells. Candidates come from what each import published,
 * from a system header that IS the name, and from the namespaces each import seeded; the first
 * candidate whose headers actually declare the spelling wins and is remembered for every later use
 * of the same template. Nothing is memoized as a failure until the last candidate has been tried,
 * so a wrong first guess does not poison the name.
 */
bool LLVMBackend::RequestCxxTypeInOwningGroup(const std::string& cxxBase,
                                              const std::string& cflatName,
                                              const std::string& spelling,
                                              const std::vector<size_t>& deps, std::string& error,
                                              const std::string& prefixSource,
                                              bool retryable,
                                              bool deferIncompleteCodegen)
{
        // B4: a clashed unnamed-namespace enum name is ambiguous as a type too, whichever group owns it.
        if (error = CxxClashedAnonEnumRefusal(cflatName); !error.empty())
            return false;
        const std::vector<size_t> order = CandidateCxxGroupsFor(cxxBase);
        if (order.empty())
            return false;
        std::vector<std::string> tried;
        // A defining group wins; groups that only declare the class are retried after the rest.
        std::vector<size_t> candidates = order;
        const size_t definingCount = order.size();
        for (size_t k = 0; k < candidates.size(); ++k)
        {
            const bool fallback = k >= definingCount;
            const bool last = k + 1 == candidates.size();
            std::vector<size_t> requestDeps = deps;
            std::vector<size_t> specializationGroups;
            const auto& owner = cxxImportGroups_[candidates[k]];
            auto specializes = [&](size_t index, const std::string& templateName) {
                return std::any_of(
                    cxxImportGroups_[index].specializedTemplates.begin(),
                    cxxImportGroups_[index].specializedTemplates.end(), [&](std::string name) {
                        size_t pos = 0;
                        while ((pos = name.find('.', pos)) != std::string::npos)
                        { name.replace(pos, 1, "::"); pos += 2; }
                        return name == templateName;
                    });
            };
            auto addSpecializationGroup = [&](size_t index) {
                if (std::find(requestDeps.begin(), requestDeps.end(), index) == requestDeps.end())
                    requestDeps.push_back(index);
                if (std::find(specializationGroups.begin(), specializationGroups.end(), index)
                    == specializationGroups.end())
                    specializationGroups.push_back(index);
            };
            for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
            {
                if (i == candidates[k] || cxxImportGroups_[i].defines != owner.defines) continue;
                if (specializes(i, cxxBase)) addSpecializationGroup(i);
            }
            std::string ownerDot = cxxBase;
            size_t ownerPos = 0;
            while ((ownerPos = ownerDot.find("::", ownerPos)) != std::string::npos)
            { ownerDot.replace(ownerPos, 2, "."); ++ownerPos; }
            std::unordered_set<std::string> visitedVariableTemplates;
            std::vector<std::string> variableTemplateWorklist;
            std::vector<std::string> variableTemplateClosure;
            if (auto dependencies = owner.variableTemplateDependencies.find(ownerDot);
                dependencies != owner.variableTemplateDependencies.end())
                for (const std::string& dependency : dependencies->second)
                    if (visitedVariableTemplates.insert(dependency).second)
                        variableTemplateWorklist.push_back(dependency);
            while (!variableTemplateWorklist.empty())
            {
                const std::string dependency = std::move(variableTemplateWorklist.back());
                variableTemplateWorklist.pop_back();
                variableTemplateClosure.push_back(dependency);
                for (const CxxImportGroup& group : cxxImportGroups_)
                {
                    if (group.defines != owner.defines) continue;
                    if (auto dependencies = group.variableTemplateDependencies.find(dependency);
                        dependencies != group.variableTemplateDependencies.end())
                        for (const std::string& transitive : dependencies->second)
                            if (visitedVariableTemplates.insert(transitive).second)
                                variableTemplateWorklist.push_back(transitive);
                }
            }
            for (const std::string& dependency : variableTemplateClosure)
            {
                std::string dependencyCxx = dependency;
                size_t dependencyPos = 0;
                while ((dependencyPos = dependencyCxx.find('.', dependencyPos))
                       != std::string::npos)
                { dependencyCxx.replace(dependencyPos, 1, "::"); dependencyPos += 2; }
                for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
                    if (i != candidates[k] && cxxImportGroups_[i].defines == owner.defines
                        && specializes(i, dependencyCxx))
                        addSpecializationGroup(i);
            }
            if (activeCxxRequestGroup_ == nullptr
                && CxxTemplateDefineMismatch(cxxBase, spelling, cflatName, candidates[k], deps, error))
                return false;
            CxxRequestGroup group = MakeCxxRequestGroup(candidates[k], requestDeps);
            group.specializationGroups = std::move(specializationGroups);
            if (group.headers.empty()) continue;
            llvm::TimeTraceScope groupScope("CxxRequestGroup", spelling + " -> " + group.label);
            CxxRequestGroupScope guard(*this, &group);
            std::string localError;
            rejectOpaqueCxxTypeResults_ = !fallback;
            if (RequestCxxForeignType(cflatName, spelling, localError, /*needDefinitions*/ true,
                                      /*explicitInstantiation*/ !deferIncompleteCodegen,
                                      /*tentative*/ !last || retryable,
                                      /*extraSource*/ {}, prefixSource,
                                      /*persistOnSuccess*/ !retryable,
                                      /*ownershipProbe*/ true,
                                      /*deferIncompleteCodegen*/ deferIncompleteCodegen))
            {
                cxxTemplateOwnerGroup_[cxxBase] = candidates[k];
                NoteCxxTypeOwner(cflatName, candidates[k], /*overwrite*/ true);
                return true;
            }
            if (!fallback && localError == kCxxOpaqueOnlyCandidate)
            {
                candidates.push_back(candidates[k]);
                continue;
            }
            tried.push_back(group.label);
            cxxRejectedOwnerProbes_[candidates[k]].insert(spelling);
            if (verbose)
                std::cout << std::format("[verbose] C++ owner candidate '{}' rejected for {}: {}\n",
                                         group.label, spelling, localError);
            // An ownership rejection is not a clang diagnostic worth relaying; it reads as
            // "no header declares" below, like any exhausted candidate list.
            if (last && order.size() == 1 && localError != kCxxOwnershipProbeRejected)
            {
                error = localError;
                return false;
            }
        }
        llvm::TimeTraceScope groupScope("CxxRequestGroup", spelling + " -> unresolved");
        std::string names;
        for (size_t i = 0; i < tried.size(); ++i) names += (i ? ", '" : "'") + tried[i] + "'";
        std::string missing;
        if (FirstUnownedCxxComponent(cflatName, missing))
            error = std::format("no imported C++ header declares '{}', a template argument of "
                                "'{}' - tried {}", missing, spelling, names);
        else
            error = std::format("no imported C++ header declares '{}' - tried {}", cxxBase, names);
        // A refusal over a still-incomplete CFlat argument is not memoized as a missing
        // header; RequestCxxType keys it on the specialization's incomplete refusal instead.
        if (!retryable) cxxForeignRequests_[cflatName] = error;
        return false;
    }

bool LLVMBackend::ExtractCFileClang(const std::string& cSourcePath, const std::vector<std::string>& driverArgs,
                           std::vector<CSigEntry>& outSigs, std::vector<CRecordEntry>& outRecords,
                           std::vector<CGlobalEntry>& outGlobals, std::vector<CTypeAliasEntry>& outTypedefs,
                           std::vector<std::string>& outIncludes, bool cxxMode,
                           uint64_t& outLongDoubleWidth, bool& outLongDoubleIsIEEEDouble,
                           std::string& outTargetTriple)
{
        llvm::TimeTraceScope extractScope("CFileExtract", cSourcePath);

        cflat_cinterop::ExtractRequest req;
        req.realPath        = cSourcePath;     // parsed from disk
        req.args            = driverArgs;
        req.cxxMode         = cxxMode;
        req.wantMacros      = false;
        req.wantIncludes    = true;
        req.requireInScope  = true;
        req.inScopeDirs.push_back(std::filesystem::path(cSourcePath).parent_path().string());
        req.definitionsOnly = true;
        req.verbose         = verbose;

        if (verbose)
            std::cout << std::format("[verbose] extracting {} signatures: {} (clang C++ API)\n",
                                     cxxMode ? "C++" : "C", cSourcePath);

        cflat_cinterop::ExtractResult raw;
        std::string err;
        if (!cflat_cinterop::ExtractCInterop(req, raw, err))
        {
            if (verbose) std::cout << std::format("[verbose]   C extraction failed: {}\n", err);
            return false;
        }
        SetCInteropTargetFacts(raw);
        outLongDoubleWidth = raw.longDoubleWidth;
        outLongDoubleIsIEEEDouble = raw.longDoubleIsIEEEDouble;
        outTargetTriple = raw.targetTriple;
        outIncludes = raw.includedFiles;

        {
            llvm::TimeTraceScope adoptScope("AdoptTypedefs", cSourcePath);
            AdoptRawTypedefs(raw);
            for (const auto& t : raw.typedefs)
            {
                CTypeAliasEntry alias;
                alias.name = t.name;
                alias.target = t.underlying;
                alias.qualifiedName = t.qualifiedName;
                outTypedefs.push_back(std::move(alias));
            }
        }
        {
            llvm::TimeTraceScope recordScope("RegisterCRecords", cSourcePath);
            // No prune here: the .c path has no scope filter, so every top-level record is wanted.
            // Pruning would drop the synthesized nested records (inScope=false) a pointer field names.
            MapRawRecords(raw, outRecords);
            RegisterCRecords(outRecords, cSourcePath);
        }
        {
            llvm::TimeTraceScope sigScope("MapSignatures", cSourcePath);
            for (const auto& rs : raw.sigs)
            {
                CSigEntry e;
                if (MapRawSig(rs, e)) outSigs.push_back(std::move(e));
            }
        }
        {
            llvm::TimeTraceScope globalScope("MapGlobals", cSourcePath);
            for (const auto& rg : raw.globals)
            {
                CGlobalEntry e;
                if (MapRawGlobal(rg, e, cxxMode)) outGlobals.push_back(std::move(e));
            }
        }
        return true;
    }

void LLVMBackend::RegisterCFileSigEntry(CFileSigCacheEntry& entry, const std::string& fileForLsp,
                                        const std::string& programAlias)
{
        // The output's up-to-date check must see the transitive includes on a hit too.
        for (const auto& dep : entry.deps) RecordDependency(dep.path);
        SetCInteropTargetFacts(entry.longDoubleWidth, entry.longDoubleIsIEEEDouble, entry.targetTriple);
        // Same adoption AdoptRawTypedefs performs on the parse path.
        for (const auto& alias : entry.typeAliases)
            if (!alias.name.empty() && !alias.target.empty() && alias.target != alias.name)
            {
                cTypedefMap_.emplace(alias.name, alias.target);
                if (!alias.qualifiedName.empty() && alias.qualifiedName != alias.name)
                    cTypedefMap_.emplace(alias.qualifiedName, alias.target);
            }
        // Records must be registered before sigs so signatures referencing struct-by-
        // value resolve to the same dataStructures entries on cache hits.
        RegisterCRecords(entry.records, fileForLsp);
        RegisterCSignatures(entry.sigs, fileForLsp, programAlias);
        RegisterCGlobals(entry.globals, fileForLsp);
    }

bool LLVMBackend::ExtractCSignatures(const std::string& cSourcePath, const std::string& programAlias, bool cxxMode)
{
        // Canonical path: stable cache key + the real .c for LSP go-to-definition.
        llvm::SmallString<256> realPath;
        std::string fileForLsp = cSourcePath;
        if (!llvm::sys::fs::real_path(cSourcePath, realPath))
            fileForLsp = realPath.str().str();

        // Defines can gate which functions a .c defines, so fold them into the cache key
        // (the file path alone is the LSP identity; the key is path + defines).
        std::string cacheKey = fileForLsp
            + (cxxMode ? "|CXX|STD" + cppStandard_ : "|C");
        for (const auto& def : cDefines_) cacheKey += "|D" + def;

        // Hash the file at most once per call, and only when actually needed.
        uint64_t currentHash = 0;
        bool haveHash = false;
        auto hashNow = [&]() -> uint64_t
        {
            if (!haveHash) { HashFileContents(fileForLsp, currentHash); haveHash = true; }
            return currentHash;
        };

        std::error_code mtEc;
        auto currentMtime = std::filesystem::last_write_time(fileForLsp, mtEc);

        // --- Cache lookup under lock. Copy the entry out, then register after the lock is
        //     released, so the global cache never serializes per-backend work. ---
        CFileSigCacheEntry hitEntry;
        bool hit = false;
        {
            std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
            auto cacheIt = cFileSigCache_.find(cacheKey);
            if (!mtEc && cacheIt != cFileSigCache_.end())
            {
                CFileSigCacheEntry& entry = cacheIt->second;
                if (entry.mtime == currentMtime)
                {
                    if (verbose) std::cout << std::format("[verbose] C signatures cache hit (mtime) for {}\n", fileForLsp);
                    hit = true;
                }
                // Timestamp moved but content may be identical - only now pay for a hash.
                else if (hashNow() == entry.hash)
                {
                    if (verbose) std::cout << std::format("[verbose] C signatures cache hit (hash) for {}\n", fileForLsp);
                    entry.mtime = currentMtime; // refresh so the next check short-circuits on mtime
                    hit = true;
                }
                if (hit)
                {
                    TouchCFileSigEntry(cacheKey, entry);
                    hitEntry = entry;
                }
            }
        }
        if (hit)
        {
            RegisterCFileSigEntry(hitEntry, fileForLsp, programAlias);
            return true;
        }

        // The disk entry is keyed on the whole clang invocation (include dirs, defines, target),
        // so a compile under different options never replays another's surface.
        const std::vector<std::string> driverArgs =
            BuildClangDriverArgs(/*headerDir*/ "", /*extraDefines*/ {}, /*errorRecovery*/ true, cxxMode);
        uint64_t diskKey = 14695981039346656037ULL;
        auto fold = [&diskKey](const std::string& s) {
            for (unsigned char c : s) { diskKey ^= c; diskKey *= 1099511628211ULL; }
        };
        fold("|SRC"); fold(fileForLsp); fold(cxxMode ? "|CXX" : "|C");
        for (const auto& arg : driverArgs) { fold("|A"); fold(arg); }
        const std::string cacheDir = GetCHeaderCacheDir();
        const bool diskAllowed = !mtEc && !cacheDir.empty();
        if (diskAllowed)
        {
            CFileSigCacheEntry diskEntry;
            std::string missReason;
            bool diskHit;
            {
                llvm::TimeTraceScope loadScope("CFileJsonLoad", fileForLsp);
                diskHit = TryLoadCHeaderDiskCache(cacheDir, diskKey, currentMtime, hashNow, diskEntry,
                                                  /*expectedRequestKey*/ {}, /*requireBitcode*/ false,
                                                  &missReason);
            }
            if (diskHit)
            {
                if (verbose) std::cout << std::format("[verbose] C signatures disk cache hit for {}\n", fileForLsp);
                {
                    std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
                    InsertCFileSigEntry(cacheKey, CFileSigCacheEntry(diskEntry), verbose);
                }
                RegisterCFileSigEntry(diskEntry, fileForLsp, programAlias);
                return true;
            }
            if (verbose)
                std::cout << std::format("[verbose] C signatures disk cache miss for {}: {}\n",
                                         fileForLsp, missReason);
        }

        // Cache miss - parse outside the lock; concurrent misses redo work harmlessly.
        // Extraction uses the clang C++ API in-process (no clang-cl needed), so LSP works too.
        if (!CountTuParse(cxxMode ? "C++ source" : "C source", cacheKey, fileForLsp, "signature extraction"))
            return false;
        CFileSigCacheEntry entry;
        std::vector<std::string> includes;
        if (!ExtractCFileClang(cSourcePath, driverArgs, entry.sigs, entry.records, entry.globals,
                               entry.typeAliases, includes, cxxMode, entry.longDoubleWidth,
                               entry.longDoubleIsIEEEDouble, entry.targetTriple))
            return false;

        // Keep only real on-disk paths in the transitive dependency list.
        // Non-existent deps would otherwise poison every later cache validation.
        std::unordered_set<std::string> seenIncludes;
        for (const auto& inc : includes)
        {
            RecordDependency(inc);
            std::error_code dec;
            auto dm = std::filesystem::last_write_time(inc, dec);
            if (dec || !seenIncludes.insert(inc).second) continue;
            CHeaderDep dep;
            dep.path  = inc;
            dep.mtime = (int64_t)dm.time_since_epoch().count();
            dep.hashTime = (int64_t)std::filesystem::file_time_type::clock::now()
                               .time_since_epoch().count();
            HashFileFnv1a(inc, dep.hash);
            entry.deps.push_back(std::move(dep));
        }

        // Records were already registered inside ExtractCFileClang (so it could map
        // struct-by-value parameter types); do not re-register here.
        RegisterCSignatures(entry.sigs, fileForLsp, programAlias);
        RegisterCGlobals(entry.globals, fileForLsp);

        if (!mtEc)
        {
            entry.mtime = currentMtime;
            entry.hash  = hashNow();
            // Same rule as the header cache: --run and LSP analysis never write to disk.
            if (diskAllowed && !runMode_ && symbolSink_ == nullptr)
                ScheduleCHeaderDiskCacheWrite(cacheDir, diskKey, currentMtime, entry.hash,
                                              CFileSigCacheEntry(entry));
            std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
            InsertCFileSigEntry(cacheKey, std::move(entry), verbose);
        }
        return true;
    }

std::string LLVMBackend::ConstIntValueSuffix(const std::string& typeName, long long value)
{
        bool isUnsigned = !typeName.empty() && typeName[0] == 'u';  // u8/u16/u32/u64
        if (isUnsigned)
        {
            unsigned bits = BitfieldStorageBits(typeName);
            uint64_t mask = (bits == 0 || bits >= 64) ? ~0ull : ((1ull << bits) - 1);
            return std::format(" = 0x{:x}", (uint64_t)value & mask);
        }
        return std::format(" = {}", value);
    }

void LLVMBackend::RegisterCEnums(const std::vector<CEnumEntry>& enums, const std::string& fileForLsp,
                                 bool cxxBoundary, size_t ownerGroup)
{
    if (ownerGroup < cxxImportGroups_.size())
        for (const CEnumEntry& e : enums)
            if (!e.enumType.empty()) NoteCxxSymbolGroup(e.enumType, ownerGroup);
        // An enum's enumerators arrive as one run sharing type, backing and promotion, so the
        // per-type work (backing mapping, owner group, resolved LLVM type) is done once per run.
        const CEnumEntry* runHead = nullptr;
        // Many enums share one underlying spelling (int, unsigned char): map each spelling once.
        std::unordered_map<std::string, std::optional<std::string>> mappedNames;
        auto mappedTypeName = [&](const std::string& spelling) -> const std::string* {
            auto [it, inserted] = mappedNames.try_emplace(spelling);
            if (inserted)
            {
                TypeAndValue mapped;
                if (MapCTypeToTypeAndValue(spelling, mapped, cxxBoundary))
                    it->second = std::move(mapped.TypeName);
            }
            return it->second ? &*it->second : nullptr;
        };
        // A type-only enum (no enumerators) registers its type, backing and promotion; it has no constants.
        for (const CEnumEntry& e : enums)
        {
            if (!e.isTypeOnly || e.enumType.empty()) continue;
            if (e.isScoped) RegisterScopedEnumType(e.enumType);
            importedEnumTypes_.insert(e.enumType);
            if (cxxBoundary && activeCxxRequestGroup_ != nullptr)
                NoteCxxTypeOwner(e.enumType, activeCxxRequestGroup_->primary);
            if (const std::string* backingName = e.underlyingType.empty() ? nullptr
                                                                           : mappedTypeName(e.underlyingType))
                RegisterEnumBackingType(e.enumType, *backingName);
            if (!e.promotedType.empty())
                if (const std::string* promotedName = mappedTypeName(e.promotedType))
                    enumPromotedTypes_[e.enumType] = *promotedName;
        }
        // C (clang): when ANY enumerator of an enum needs more than int, EVERY enumerator has the
        // enum's type, so only the enums with no such enumerator read their constants as int.
        std::unordered_set<std::string> wideCEnumTypes;
        if (!cxxBoundary)
            for (const CEnumEntry& e : enums)
                if (e.value < INT32_MIN || e.value > INT32_MAX) wideCEnumTypes.insert(e.enumType);
        /*
         * An enum tag defined by two imports must have one definition (clang: incompatible
         * definitions). The first is kept; a batch whose enumerators differ from it is refused and
         * its constants are not registered. A C++ view is compared with a C definition in either
         * order; a scoped C++ enum never matches a C one; two C++ views are not compared here.
         */
        std::unordered_set<std::string> refusedEnumTypes;
        {
            // Enumerator order is not part of the definition (clang c23 accepts a reordered repeat).
            std::unordered_map<std::string, std::vector<std::string>> batchMembers;
            std::unordered_map<std::string, std::string> batchSignatures;
            std::unordered_set<std::string> batchScoped;
            for (const CEnumEntry& e : enums)
            {
                if (e.enumType.empty() || e.name.empty() || e.isUnnamedEnum) continue;
                if (e.isScoped) batchScoped.insert(e.enumType);
                std::string& sig = batchSignatures[e.enumType];
                if (sig.empty()) sig = std::string(e.isScoped ? "scoped|" : "")
                    + e.underlyingType + "|" + e.promotedType + "|";
                batchMembers[e.enumType].push_back(e.name + "=" + std::to_string(e.value) + ";");
            }
            // Backing width in bytes (the mapped underlying type's alloc size; 0 when unmapped).
            auto enumBytes = [&](const std::string& spelling) -> uint64_t {
                TypeAndValue mapped;
                if (spelling.empty() || !MapCTypeToTypeAndValue(spelling, mapped, cxxBoundary)) return 0;
                llvm::Type* backing = GetType(mapped);
                return backing == nullptr ? 0 : module->getDataLayout().getTypeAllocSize(backing).getFixedValue();
            };
            std::unordered_map<std::string, uint64_t> batchBytes;
            for (const CEnumEntry& e : enums)
                if (!e.enumType.empty() && !batchBytes.contains(e.enumType))
                    batchBytes[e.enumType] = enumBytes(e.underlyingType);
            std::unordered_map<std::string, std::unordered_map<std::string, std::string>> batchValues;
            for (const CEnumEntry& e : enums)
                if (!e.enumType.empty() && !e.name.empty() && !e.isUnnamedEnum)
                    batchValues[e.enumType][e.name] = std::to_string(e.value);
            for (auto& [enumType, members] : batchMembers)
            {
                std::sort(members.begin(), members.end());
                for (const std::string& m : members) batchSignatures[enumType] += m;
            }
            for (const auto& [enumType, sig] : batchSignatures)
            {
                auto prior = cEnumDefs_.find(enumType);
                if (prior == cEnumDefs_.end())
                {
                    cEnumDefs_.emplace(enumType, CEnumLayoutDef{ fileForLsp, sig, cxxBoundary,
                        batchScoped.count(enumType) != 0, batchValues[enumType], batchBytes[enumType] });
                    continue;
                }
                if (prior->second.isCxx && cxxBoundary) continue;
                bool clash = prior->second.signature != sig;
                if (prior->second.isCxx != cxxBoundary)
                {
                    // Cross view: a scoped enum never matches a C one; shared enumerators must agree.
                    clash = prior->second.scoped != (batchScoped.count(enumType) != 0)
                        || (prior->second.bytes != 0 && batchBytes[enumType] != 0
                            && prior->second.bytes != batchBytes[enumType]);
                    for (const auto& [name, value] : batchValues[enumType])
                        if (auto shared = prior->second.values.find(name);
                            shared != prior->second.values.end() && shared->second != value)
                            clash = true;
                }
                if (!clash) continue;
                LogError(std::format("C enum '{}' is defined differently in '{}' and '{}'; "
                    "one tag takes one layout", enumType,
                    ShortenImportPathForDisplay(prior->second.file), ShortenImportPathForDisplay(fileForLsp)));
                refusedEnumTypes.insert(enumType);
            }
        }
        std::string runBacking;
        bool runTypeResolved = false;
        llvm::IntegerType* runIntTy = nullptr;
        std::string lastNamespacePrefix;
        for (const CEnumEntry& e : enums)
        {
            if (e.name.empty()) continue;
            if (!e.enumType.empty() && refusedEnumTypes.count(e.enumType) != 0) continue;
            const bool sameRun = runHead != nullptr && !e.enumType.empty()
                && e.isScoped == runHead->isScoped && e.isUnnamedEnum == runHead->isUnnamedEnum
                && e.enumType == runHead->enumType
                && e.underlyingType == runHead->underlyingType
                && e.promotedType == runHead->promotedType;
            if (!sameRun)
            {
                runHead = &e;
                runTypeResolved = false;
                runIntTy = nullptr;
                if (e.isScoped && !e.enumType.empty()) RegisterScopedEnumType(e.enumType);
                if (!e.enumType.empty()) importedEnumTypes_.insert(e.enumType);
                if (cxxBoundary && activeCxxRequestGroup_ != nullptr && !e.enumType.empty())
                    NoteCxxTypeOwner(e.enumType, activeCxxRequestGroup_->primary);
                if (!e.enumType.empty() && !e.underlyingType.empty())
                {
                    const std::string* backingName = mappedTypeName(e.underlyingType);
                    if (backingName != nullptr) RegisterEnumBackingType(e.enumType, *backingName);
                    if (!e.promotedType.empty())
                        if (const std::string* promotedName = mappedTypeName(e.promotedType))
                            enumPromotedTypes_[e.enumType] = *promotedName;
                }
                runBacking = e.enumType.empty() ? std::string{} : GetEnumBackingType(e.enumType);
            }
            if (!e.enumType.empty() && runBacking.empty())
            {
                if (verbose)
                    std::cout << std::format("[verbose]   skipping enum constant '{}': enum type '{}' has no supported backing\n",
                                             e.name, e.enumType);
                continue;
            }
            // `E.v` spelling of a scoped enumerator: remember the bare name for the undefined-name hint.
            if (cxxBoundary && e.isScoped && e.name.size() > e.enumType.size()
                && e.name.compare(0, e.enumType.size(), e.enumType) == 0 && e.name[e.enumType.size()] == '.')
                scopedCppEnumeratorHints_.try_emplace(e.name.substr(e.enumType.size() + 1), e.enumType);
            if (cxxBoundary && RefuseCxxAnonEnumeratorClash(e.name, e.anonNamespaceFile, fileForLsp))
                continue;
            // First writer wins: a hand-written declaration or an earlier header takes
            // precedence over a duplicate constant name.
            if (globalNamedVariable.count(e.name)) continue;
            // A qualified C++ enumerator ("ns.Cls.Kind.One") needs every dotted prefix registered
            // as a namespace before the name resolves at a use site. Consecutive enumerators of
            // one enum share the whole prefix, registered by the first.
            if (const size_t lastDot = e.name.rfind('.'); lastDot != std::string::npos)
            {
                if (e.name.size() > lastDot && lastNamespacePrefix.size() == lastDot
                    && e.name.compare(0, lastDot, lastNamespacePrefix) == 0)
                {
                    // already registered
                }
                else
                {
                    for (size_t pos = 0; (pos = e.name.find('.', pos)) != std::string::npos; ++pos)
                        RegisterNamespace(e.name.substr(0, pos));
                    lastNamespacePrefix.assign(e.name, 0, lastDot);
                }
            }

            bool wide = (e.value < INT32_MIN || e.value > INT32_MAX);
            // C17 6.4.4.3p3: the constant is int, so its arithmetic reads int. TypeName keeps the enum
            // (overload identity); EnumBacking carries the signedness.
            const bool cIntConstant = !cxxBoundary && !e.isScoped && !e.enumType.empty()
                && wideCEnumTypes.count(e.enumType) == 0;
            // A constant of an enum with no name that clang types past int (CClangExtract FillRawEnum).
            const std::string* unnamedType = e.enumType.empty() && !e.underlyingType.empty()
                ? mappedTypeName(e.underlyingType) : nullptr;
            TypeAndValue tv;
            tv.TypeName     = unnamedType != nullptr ? *unnamedType
                : e.enumType.empty() ? (wide ? "i64" : "int") : e.enumType;
            std::string enumBacking = e.enumType.empty() ? std::string{}
                : cIntConstant ? std::string("int") : runBacking;
            if (!enumBacking.empty() || tv.Rare.engaged()) tv.Rare.mut().EnumBacking = std::move(enumBacking);
            tv.IsScopedEnum = e.isScoped;
            tv.VariableName = e.name;
            tv.Pointer      = false;
            llvm::Constant* c = nullptr;
            if (!e.enumType.empty() && !cIntConstant)
            {
                if (!runTypeResolved)
                {
                    runIntTy = llvm::dyn_cast_or_null<llvm::IntegerType>(GetType(tv));
                    runTypeResolved = true;
                }
                if (auto* et = runIntTy)
                    // Unsigned backings hold values past the signed range (u8 enumerator 200):
                    // truncate to the backing width instead of asserting on the sign.
                    c = llvm::ConstantInt::get(et, llvm::APInt(et->getBitWidth(), (uint64_t)e.value,
                                                              e.value < 0, /*implicitTrunc*/ true));
            }
            if (unnamedType != nullptr)
                if (auto* ut = llvm::dyn_cast_or_null<llvm::IntegerType>(GetType(tv)))
                    c = llvm::ConstantInt::get(ut, llvm::APInt(ut->getBitWidth(), (uint64_t)e.value,
                                                              e.value < 0, /*implicitTrunc*/ true));
            if (c == nullptr)
                c = wide ? static_cast<llvm::Constant*>(builder->getInt64((uint64_t)e.value))
                         : static_cast<llvm::Constant*>(builder->getInt32((uint32_t)(int32_t)e.value));
            auto* sink = GetSymbolSink();
            const std::string sinkTypeName = sink != nullptr ? tv.TypeName : std::string{};
            if (auto* gv = CreateGlobalVariable(std::move(tv), c))
            {
                importedEnumeratorGlobals_.insert(std::string(gv->getName()));
                if (cxxBoundary && e.isUnnamedEnum)
                {
                    cxxUnnamedEnumExpressions_.insert_or_assign(gv, CxxNameFromCflat(e.name));
                    RememberCxxUnnamedEnumKey(e.enumType, CxxNameFromCflat(e.name));
                }
            }

            if (sink != nullptr)
            {
                // An unnamed enum's key is internal: show its alias, else the master spelling.
                const std::string shown = CxxUnnamedEnumDisplayName(sinkTypeName);
                sink->Register(SymbolKind::Variable, e.name, fileForLsp, e.line, e.col < 0 ? 0 : e.col,
                               (shown.empty() ? sinkTypeName : shown) + " " + e.name
                                   + ConstIntValueSuffix(shown.empty() ? sinkTypeName
                                           // Only a u64 backing changes the value text; else the master i64 form.
                                           : (GetEnumBackingType(sinkTypeName) == "u64" ? std::string("u64")
                                                                                        : std::string("i64")),
                                       e.value));
            }
        }
        if (verbose)
            std::cout << std::format("[verbose]   registered {} C enum constant(s) from {}\n", enums.size(), fileForLsp);
    }

/*
 * Headers imported on separate `import cpp` lines are extracted as separate translation units,
 * so a `using ry::E;` in one and an `enum class E` in the same namespace in another are never
 * seen together by clang. Including both in one TU is ill-formed ("target of using declaration
 * conflicts with declaration already in scope"); diagnose the same shape here instead of letting
 * the first registration silently win. Types (enums, classes, aliases, class using-declarations)
 * and values are separate categories (a class and a function may share a name); functions form
 * overload sets, so function vs function is never a conflict. A name bound again by the same
 * header, or to the same entity, stays silent.
 */
void LLVMBackend::CheckCxxNamespaceConflicts(const std::vector<CSigEntry>& sigs,
                                             const std::vector<CEnumEntry>& enums,
                                             const std::vector<CTypeAliasEntry>& aliases,
                                             const std::vector<CGlobalEntry>& globals,
                                             const std::vector<CRecordEntry>& records,
                                             const std::vector<std::string>& classTemplateNames,
                                             const std::vector<std::string>& variableTemplateNames,
                                             const std::vector<std::pair<std::string, std::string>>& classUsings,
                                             const std::vector<cflat_cinterop::RawFunctionTemplate>& functionTemplates,
                                             const std::string& fileForLsp)
{
        // The file name is interned once per call so an entity carries a pointer, not a copy.
        const std::string* const fileKey = &*cxxNamespaceFiles_.insert(fileForLsp).first;
        cxxNamespaceEntities_.reserve(cxxNamespaceEntities_.size() + sigs.size() + enums.size() * 2
                                      + aliases.size() + globals.size() + records.size()
                                      + classTemplateNames.size() + variableTemplateNames.size()
                                      + classUsings.size());
        auto note = [&](const std::string& name, CxxNamespaceEntity ent) {
            if (name.find('.') == std::string::npos) return;   // namespace members only
            const std::string key = (ent.isType ? "T:" : "V:") + name;
            auto [it, inserted] = cxxNamespaceEntities_.try_emplace(key);
            if (inserted)
            {
                it->second = std::move(ent);
                it->second.file = fileKey;
                return;
            }
            ent.file = fileKey;
            const CxxNamespaceEntity& prev = it->second;
            if (prev.file == ent.file) return;
            if (prev.kind == "function" && ent.kind == "function") return;
            if (prev.kind == ent.kind && (prev.identity.empty() || ent.identity.empty())) return;
            if (prev.identity == ent.identity) return;
            auto base = [](const std::string& f) {
                return std::filesystem::path(f).filename().string();
            };
            LogErrorMessage("C++ declaration conflicts with a declaration already in scope: '{}' is {} "
                            "in '{}' but {} in '{}'",
                            { name, ent.describe, base(*ent.file), prev.describe, base(*prev.file) });
        };
        for (const CSigEntry& s : sigs)
            if (s.isCxx)
                note(s.name, { false, "function", "function:" + s.name,
                               "a function", nullptr });
        for (const CEnumEntry& e : enums)
        {
            // An unnamed-namespace spelling is per header; a clash is refused at use instead.
            if (e.isTypeOnly || !e.anonNamespaceFile.empty()) continue;
            const std::string of = e.enumType.empty() ? std::string{} : " of '" + e.enumType + "'";
            note(e.name, { false, "enumerator",
                           "enumerator:" + e.enumType + "=" + std::to_string(e.value),
                           "an enumerator" + of, nullptr });
            if (!e.enumType.empty() && !e.isUnnamedEnum)
                note(e.enumType, { true, "enum", "enum:" + e.enumType, "an enum", nullptr });
        }
        // A class is identified by its canonical qualified name, so a forward declaration, a
        // definition and a `using` of the same class all read as one entity.
        std::unordered_set<std::string> batchClasses;
        for (const CRecordEntry& r : records)
        {
            batchClasses.insert(r.name);
            const bool isTemplateSpecialization = r.canonicalCtype.find('<') != std::string::npos;
            note(r.name, { true, "class",
                           (isTemplateSpecialization ? "class-template:" : "class:") + r.name,
                           "a class", nullptr });
        }
        // A class template also occupies the value namespace: clang refuses it against a function,
        // a variable or an enumerator of the same name (a plain class does not, so it stays silent).
        for (const std::string& t : classTemplateNames)
        {
            batchClasses.insert(t);
            note(t, { true, "class", "class-template:" + t, "a class template", nullptr });
            note(t, { false, "class template", "class-template:" + t, "a class template", nullptr });
        }
        // Variable templates share their name with class declarations and value entities in clang.
        for (const std::string& t : variableTemplateNames)
        {
            note(t, { true, "variable template", "variable-template:" + t,
                      "a variable template", nullptr });
            note(t, { false, "variable template", "variable-template:" + t,
                      "a variable template", nullptr });
        }
        for (const auto& ft : functionTemplates)
            if (ft.kind == cflat_cinterop::RawFunctionTemplate::Free && !ft.name.empty())
                note(ft.name, { false, "function", "function-template:" + ft.name,
                                "a function template", nullptr });
        for (const auto& [alias, target] : classUsings)
            note(alias, { true, "alias", "class:" + target, "an alias of '" + target + "'", nullptr });
        // A per-group static (__cflat_sv_<16 hex>_<mangled>) is the same declaration in every group.
        auto globalIdentity = [](const std::string& linkage) {
            constexpr std::string_view prefix = "__cflat_sv_";
            constexpr size_t aliasLength = prefix.size() + 16 + 1;
            if (linkage.size() > aliasLength && linkage.starts_with(prefix) && linkage[aliasLength - 1] == '_')
                return linkage.substr(aliasLength);
            return linkage;
        };
        for (const CGlobalEntry& g : globals)
            note(g.name, { false, "variable", globalIdentity(g.linkageName), "a variable", nullptr });
        for (const CTypeAliasEntry& a : aliases)
        {
            const std::string& name = a.qualifiedName.empty() ? a.name : a.qualifiedName;
            // `typedef W<int> Name;` names a class (type) and a value-namespace entity, as clang
            // refuses it against a same-named class, class template, function, variable or enumerator.
            if (!a.cxxSpecialization.empty() && !a.isCxxAliasTemplate && !a.target.empty())
            {
                const std::string spec = "specialization:" + a.cxxSpecialization;
                note(name, { true, "alias", spec, "an alias of '" + a.cxxSpecialization + "'", nullptr });
                note(name, { false, "alias", spec, "an alias of '" + a.cxxSpecialization + "'", nullptr });
                continue;
            }
            if (!a.cxxSpecialization.empty() || a.isCxxAliasTemplate || a.target.empty()) continue;
            TypeAndValue tv;
            if (!MapCTypeToTypeAndValue(a.target, tv, true) || tv.Pointer || tv.TypeName == name)
                continue;
            // Compare only aliases of a named enum or record; spelling noise on builtin
            // typedefs across TUs must not read as two entities.
            const bool isEnum = !GetEnumBackingType(tv.TypeName).empty();
            if (!isEnum && dataStructures.find(tv.TypeName) == dataStructures.end()
                && !batchClasses.count(tv.TypeName))
                continue;
            note(name, { true, "alias", (isEnum ? "enum:" : "class:") + tv.TypeName,
                         "an alias of '" + tv.TypeName + "'", nullptr });
        }
}

/*
 * An unnamed-namespace enum's "Enum.Enumerator" (anonFile = its header) and any other binding of
 * that spelling (anonFile empty) from another header have no single referent. Returns true when
 * `name` must NOT bind: the bound entry is withdrawn and every use reports the refusal. The same
 * header reached again binds once.
 */
bool LLVMBackend::RefuseCxxAnonEnumeratorClash(const std::string& name, const std::string& anonFile,
                                               const std::string& otherFile)
{
        if (name.find('.') == std::string::npos) return false;
        if (auto rit = cxxBindingRefusals_.find(name);
            rit != cxxBindingRefusals_.end() && rit->second.starts_with(std::format("'{}' is ambiguous:", name)))
            return true;
        auto base = [](const std::string& f) { return std::filesystem::path(f).filename().string(); };
        const std::string enumName = name.substr(0, name.rfind('.'));
        const std::string prefix = enumName + ".";
        // B4: the enum name itself is ambiguous, so every use of it (members too) is refused.
        std::string reason;
        const auto headerIt = cxxAnonEnumHeaders_.find(enumName);
        if (auto clashed = cxxClashedAnonEnums_.find(enumName); clashed != cxxClashedAnonEnums_.end())
            reason = clashed->second;
        else if (anonFile.empty())
        {
            if (headerIt == cxxAnonEnumHeaders_.end()) return false;
            reason = std::format("C++ enum '{}' is declared in an anonymous namespace in '{}', and '{}' "
                                 "declares '{}' too; CFlat cannot tell which one is meant - give the enum "
                                 "a named namespace", enumName, base(headerIt->second), base(otherFile), name);
        }
        else if (headerIt != cxxAnonEnumHeaders_.end())
        {
            std::error_code ec;
            if (headerIt->second == anonFile
                || (std::filesystem::equivalent(headerIt->second, anonFile, ec) && !ec))
            {
                if (cxxAnonEnumeratorFiles_.count(name)) return true;   // one header, already bound
                cxxAnonEnumeratorFiles_.emplace(name, anonFile);
                return false;
            }
            reason = std::format("C++ enum '{}' is declared in an anonymous namespace in both '{}' and '{}'; "
                                 "cflat cannot tell them apart - give one a named namespace",
                                 enumName, base(headerIt->second), base(anonFile));
        }
        else
        {
            // First anonymous enumerator of this name: a namespace member bound earlier clashes with it.
            std::string other;
            for (const auto& [key, var] : globalNamedVariable)
                if (key.starts_with(prefix) && !cxxAnonEnumeratorFiles_.count(key)) { other = key; break; }
            if (other.empty())
            {
                cxxAnonEnumHeaders_.emplace(enumName, anonFile);
                cxxAnonEnumeratorFiles_.emplace(name, anonFile);
                return false;
            }
            const auto prev = cxxNamespaceEntities_.find("V:" + other);
            const bool known = prev != cxxNamespaceEntities_.end() && prev->second.file != nullptr;
            reason = std::format("C++ enum '{}' is declared in an anonymous namespace in '{}', and {} "
                                 "declares '{}' too; CFlat cannot tell which one is meant - give the enum "
                                 "a named namespace", enumName, base(anonFile),
                                 known ? "'" + base(*prev->second.file) + "'" : std::string("another import"),
                                 other);
        }
        // C++ finds the enum name itself ambiguous, so every bound member of it is withdrawn.
        cxxClashedAnonEnums_.try_emplace(enumName, reason);
        auto withdraw = [&](const std::string& member) {
            cxxBindingRefusals_[member] = std::format("'{}' is ambiguous: {}", member, reason);
            globalNamedVariable.erase(member);
            constGlobalInts_.erase(member);
            constGlobalIntTypes_.erase(member);
        };
        withdraw(name);
        std::vector<std::string> bound;
        for (const auto& [member, var] : globalNamedVariable)
            if (member.starts_with(prefix)) bound.push_back(member);
        for (const auto& [member, file] : cxxAnonEnumeratorFiles_)
            if (member.starts_with(prefix)) bound.push_back(member);
        for (const auto& member : bound) withdraw(member);
        return true;
}

/*
 * Records a C++ global about to bind under `e.name`. Returns true when the name must NOT bind:
 * it is already refused as ambiguous (whatever links the new entry has), or `e` is an
 * internal-linkage variable that another group defines differently. Two import groups own two
 * objects of an internal variable; it stays bound only when they cannot differ for a CFlat
 * read: the same group's object reached again, or a const (folded or not) from the same
 * declaration with the same evaluated value. Mutable storage and differing values refuse.
 * On refusal the bound entry is withdrawn and every use reports the refusal.
 */
bool LLVMBackend::NoteCxxGroupStatic(const CGlobalEntry& e, bool folded, const std::string& importHeader)
{
        const std::string ambiguityPrefix = std::format("'{}' is ambiguous:", e.name);
        if (auto rit = cxxBindingRefusals_.find(e.name);
            rit != cxxBindingRefusals_.end() && rit->second.starts_with(ambiguityPrefix))
            return true;
        if (!e.isInternalLinkage) return false;
        auto it = cxxGroupStatics_.find(e.name);
        if (it == cxxGroupStatics_.end())
        {
            if (globalNamedVariable.count(e.name)) return false;  // not ours; first writer wins
            cxxGroupStatics_[e.name] = { e.file, e.line, e.col, e.linkageName, folded, e.isConst,
                                         e.constantValue, e.floatValue, e.constInitHash, importHeader };
            return false;
        }
        const CxxGroupStaticOrigin& prev = it->second;
        // One header reached through two groups may be spelled with different separators or
        // `.`/`..` segments (Windows: `\` vs `/`); compare file identity, never the lexical form
        // (`link/../a.h` through a symlink is another file). Unresolvable paths stay distinct.
        std::error_code sameEc;
        const bool sameDeclFile = prev.declFile == e.file
            || (!prev.declFile.empty() && !e.file.empty()
                && std::filesystem::equivalent(prev.declFile, e.file, sameEc) && !sameEc);
        bool same = prev.folded == folded;
        if (same && folded)
            same = sameDeclFile && prev.line == e.line && prev.col == e.col
                   && (e.isFloatConstant ? std::bit_cast<uint64_t>(prev.floatValue)
                                               == std::bit_cast<uint64_t>(e.floatValue)
                                         : prev.constantValue == e.constantValue);
        else if (same && prev.linkageName != e.linkageName)
            // Another group's object. A const one of the same declaration with the same evaluated
            // value reads alike; anything else (mutable, another value) is ambiguous.
            same = e.isConst && prev.isConst && e.constInitHash != 0
                   && prev.constInitHash == e.constInitHash && sameDeclFile
                   && prev.line == e.line && prev.col == e.col;
        if (same) return true;
        auto base = [](const std::string& f) {
            return std::filesystem::path(f).filename().string();
        };
        // Grouping imports helps only one declaration reached twice; distinct definitions are a
        // clang redefinition, so their hint is rename or remove.
        const bool sharedDecl = sameDeclFile && prev.line == e.line && prev.col == e.col;
        if (!sharedDecl)
            cxxBindingRefusals_[e.name] = std::format(
                "{} C++ internal-linkage variable '{}' is defined in both '{}' and '{}' as distinct "
                "definitions; CFlat cannot tell which one is meant. Rename one of the conflicting "
                "declarations or remove one so a single '{}' remains;",
                ambiguityPrefix, e.name, base(prev.declFile.empty() ? prev.importHeader : prev.declFile),
                base(e.file.empty() ? importHeader : e.file), e.name);
        else
            cxxBindingRefusals_[e.name] = std::format(
                "{} C++ internal-linkage variable '{}' from '{}' has one copy per import group, and "
                "the imports of '{}' and '{}' each reach it; CFlat cannot tell which one is meant. "
                "Import them in one group so the variable has one copy: import cpp {{\"{}\", \"{}\"}};",
                ambiguityPrefix, e.name, base(e.file.empty() ? importHeader : e.file),
                base(prev.importHeader), base(importHeader),
                base(prev.importHeader), base(importHeader));
        globalNamedVariable.erase(e.name);
        constGlobalInts_.erase(e.name);
        constGlobalIntTypes_.erase(e.name);
        cxxGroupStatics_.erase(it);
        return true;
}

/*
 * A complete C array declaration (`int a[3]`, from the .c defining it) completes an earlier
 * `extern int a[]` of the same element type, as in one C translation unit: the declaration is
 * replaced so its uses see the extent. False when `e` completes nothing.
 */
bool LLVMBackend::CompleteIncompleteCArrayGlobal(const CGlobalEntry& e)
{
        auto prior = globalNamedVariable.find(e.name);
        auto known = globalVariableTypes.find(e.name);
        if (prior == globalNamedVariable.end() || known == globalVariableTypes.end()
            || !known->second.IsIncompleteArrayGlobal || !prior->second->isDeclaration()
            || e.type.ConstArraySize == 0 || e.type.IsIncompleteArrayGlobal || e.isCxxConstexpr)
            return false;
        TypeAndValue tv = e.type;
        tv.VariableName = e.name;
        auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(GetType(tv));
        auto* priorArray = llvm::dyn_cast<llvm::ArrayType>(prior->second->getValueType());
        if (array == nullptr || priorArray == nullptr
            || array->getElementType() != priorArray->getElementType()
            || tv.Rare.get().ConstInnerDimensions != known->second.Rare.get().ConstInnerDimensions)
            return false;
        llvm::GlobalVariable* old = prior->second;
        globalNamedVariable.erase(prior);
        globalTypeCache_.erase(old);
        const std::string symbol = old->getName().str();
        old->setName("");
        auto* fresh = CreateGlobalVariable(tv, nullptr, /*threadLocal*/ false, /*userAlign*/ 0,
            /*externalDecl*/ true, /*srcIsUnsigned*/ false,
            e.linkageName.empty() ? symbol : e.linkageName);
        if (fresh == nullptr)
        {
            old->setName(symbol);
            globalNamedVariable[e.name] = old;
            return false;
        }
        if (old->getDLLStorageClass() != llvm::GlobalValue::DefaultStorageClass)
            fresh->setDLLStorageClass(old->getDLLStorageClass());
        old->replaceAllUsesWith(fresh);
        old->eraseFromParent();
        return true;
}

void LLVMBackend::RegisterCGlobals(const std::vector<CGlobalEntry>& globals, const std::string& fileForLsp,
        size_t ownerGroup)
{
        for (const CGlobalEntry& e : globals)
        {
            if (e.name.empty()) continue;
            // XHDR: note the group before any skip below, so a later group that declares the name joins it.
            if (e.fromCxxHeader && ownerGroup < cxxImportGroups_.size())
                NoteCxxSymbolGroup(e.name, ownerGroup);
            // FNREFARG: a C++ reference to a function POINTER is no function reference (NEW-1).
            if (e.type.IsCxxRefToPointer && !e.linkageName.empty())
                cxxRefToPointerGlobalSymbols_.insert(e.linkageName);
            if (!e.bindRefusal.empty())
            {
                if (!globalNamedVariable.count(e.name))
                    cxxBindingRefusals_[e.name] = e.bindRefusal;
                continue;
            }
            // A by-value C global of a tag a CFlat struct shadows has no C layout: refuse its uses.
            if (!e.fromCxxHeader && IsShadowedCTagByValue(e.type))
            {
                if (!globalNamedVariable.count(e.name))
                    cxxBindingRefusals_[e.name] = std::format(
                        "cannot use '{}': its type is the C layout of '{}', which the CFlat struct '{}' shadows",
                        e.name, e.type.TypeName, e.type.TypeName);
                continue;
            }
            if (!globalNamedVariable.count(e.name) && e.type.ConstArraySize > 0 && !e.type.Pointer
                && cxxNontrivialRecords_.count(e.type.TypeName) != 0)
            {
                std::string arrayType = e.type.TypeName;
                arrayType += std::format("[{}]", e.type.ConstArraySize);
                for (uint64_t dim : e.type.Rare.get().ConstInnerDimensions)
                    arrayType += std::format("[{}]", dim);
                cxxBindingRefusals_[e.name] = std::format(
                    "array type '{}' has a non-trivial element type and global '{}' cannot be bound",
                    arrayType, e.name);
                continue;
            }
            if (auto it = cxxBindingRefusals_.find(e.name);
                it != cxxBindingRefusals_.end() && it->second.starts_with("global array '"))
                cxxBindingRefusals_.erase(it);
            // Each import group owns its C++ internal statics (V14), so a CFlat use of a name two
            // groups define as two objects has no single referent: it is refused as ambiguous.
            const bool folded = e.isCxxConstexpr && e.isCompileTimeConstant && e.linkageName.empty();
            if (RefuseCxxAnonEnumeratorClash(e.name, {}, e.file.empty() ? fileForLsp : e.file)) continue;
            if (NoteCxxGroupStatic(e, folded, fileForLsp)) continue;
            if (CompleteIncompleteCArrayGlobal(e)) continue;
            if (globalNamedVariable.count(e.name)) continue;  // first writer wins

            TypeAndValue tv = e.type;
            tv.VariableName = e.name;
            const bool isConstant = e.isCxxConstexpr && e.isCompileTimeConstant;
            llvm::Constant* init = nullptr;
            if (isConstant)
            {
                llvm::Type* valueType = GetType(tv);
                if (valueType->isIntegerTy())
                {
                    init = llvm::ConstantInt::get(
                        valueType,
                        llvm::APInt(valueType->getIntegerBitWidth(), (uint64_t)e.constantValue,
                                    /*isSigned=*/true, /*implicitTrunc=*/true));
                }
                else if (e.isFloatConstant && valueType->isFloatingPointTy())
                    init = llvm::ConstantFP::get(valueType, e.floatValue);
                else
                {
                    if (verbose)
                        std::cout << std::format(
                            "[verbose]   C++ namespace variable {} not bound: mapped type is not an integer or floating point type",
                            e.name) << "\n";
                    continue;
                }
            }
            // A C header static's own storage (CFlat's private copy, not the .c object's).
            else if (e.isCHeaderStatic && e.hasStaticInit)
            {
                llvm::Type* valueType = GetType(tv);
                if (e.isStringInit)
                    init = llvm::cast<llvm::Constant>(CreateGlobalString(".str", e.stringValue));
                else if (valueType->isIntegerTy())
                    init = llvm::ConstantInt::get(valueType,
                        llvm::APInt(valueType->getIntegerBitWidth(), (uint64_t)e.constantValue,
                                    /*isSigned=*/true, /*implicitTrunc=*/true));
                else if (e.isFloatConstant && valueType->isFloatingPointTy())
                    init = llvm::ConstantFP::get(valueType, e.floatValue);
                else
                    init = llvm::Constant::getNullValue(valueType);
            }

            for (size_t pos = 0; (pos = e.name.find('.', pos)) != std::string::npos; ++pos)
                RegisterNamespace(e.name.substr(0, pos));
            if (e.isCxxConstexpr || !e.linkageName.empty()) NoteCxxForeignNamespace(e.name);
            const bool ownStorage = e.isCHeaderStatic && e.hasStaticInit && !isConstant;
            auto* global = CreateGlobalVariable(tv, init, /*threadLocal*/ false,
                /*userAlign*/ 0, /*externalDecl*/ !isConstant && !ownStorage, /*srcIsUnsigned*/ false,
                e.linkageName);
            if (global != nullptr && e.isCHeaderStatic && !global->isDeclaration())
                global->setLinkage(llvm::GlobalValue::InternalLinkage);
            // Marks CFlat's own copy: a folded const keeps this storage for '&G' (F1).
            if (global != nullptr && e.isCHeaderStatic)
                global->setMetadata("cflat.c-header-static",
                    llvm::MDNode::get(*context, llvm::MDString::get(*context, "true")));
            if (e.isDllImport && global != nullptr && global->isDeclaration())
                global->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
            if (global != nullptr && !e.fromCxxHeader) cGlobalSymbols_.insert(global->getName().str());
            if (global != nullptr && e.fromCxxHeader) cxxHeaderGlobalSymbols_.insert(global->getName().str());
            if (global != nullptr && e.fromCxxHeader && ownerGroup < cxxImportGroups_.size())
                NoteCxxSymbolGroup(global->getName().str(), ownerGroup);
            if (global != nullptr && e.fromCxxHeader && isConstant && !e.foldedObjectSymbol.empty())
                cxxFoldedObjectSymbols_[global->getName().str()] = e.foldedObjectSymbol;
            if (global != nullptr && e.isCxxConstexpr && e.isCompileTimeConstant && e.isFloatConstant)
                global->setMetadata("cflat.cxx.constexpr.float",
                    llvm::MDNode::get(*context, llvm::MDString::get(*context, "true")));
            if (isConstant)
            {
                SetCxxConstGlobalInt(e.name, tv, init, e.constantValue);
                SetCxxConstGlobalInt(global->getName().str(), tv, init, e.constantValue);
            }

            if (auto* s = GetSymbolSink())
            {
                const std::string typeText = isConstant
                    ? SpellType(*this, tv)
                    : (CxxUnnamedEnumDisplayName(tv.TypeName).empty() ? tv.TypeName
                                                                    : CxxUnnamedEnumDisplayName(tv.TypeName))
                        + (tv.Pointer ? "*" : "");
                s->Register(SymbolKind::Variable, e.name, fileForLsp, e.line, e.col < 0 ? 0 : e.col,
                            typeText + " " + e.name
                                + (isConstant ? ConstIntValueSuffix(tv.TypeName, e.constantValue)
                                              : ""));
            }
        }
        RegisterCMacroAliases({}, {}, fileForLsp);
        if (verbose)
            std::cout << std::format("[verbose]   registered {} C global(s) from {}\n", globals.size(), fileForLsp);
    }

/*
 * Add unnamed [N x u8] filler fields so the LLVM struct reproduces clang's field offsets and
 * any data clang places past the last stored field; trailing padding for an over-aligned record
 * is added by CreateStructType from the record's alignment. A padding field carries an empty VariableName,
 * which every consumer (LSP registration, member lookup) already treats as a synthetic slot.
 */
void LLVMBackend::InsertCxxLayoutPadding(const CRecordEntry& r, std::vector<DeclTypeAndValue>& fields)
{
        if (fields.size() != r.fields.size()) return;   // shape changed; the verifier reports it
        const llvm::DataLayout& dl = module->getDataLayout();
        // Size every gap first: any bail-out leaves `fields` untouched, and a record that needs
        // no padding (the usual case) is left as it is instead of being copied field by field.
        std::vector<uint64_t> gaps(fields.size(), 0);
        bool padded = false;
        uint64_t at = 0;
        for (size_t i = 0; i < fields.size(); ++i)
        {
            llvm::Type* ft = GetType(fields[i]);
            if (ft == nullptr || !ft->isSized()) return;
            uint64_t want = r.fields[i].offsetBytes;
            uint64_t natural = r.isPacked
                ? at
                : llvm::alignTo(at, dl.getABITypeAlign(ft).value());
            if (want < natural) return;                 // cannot be reached by padding; verifier reports
            if (want > natural)
            {
                gaps[i] = want - natural;
                padded = true;
                at = want;
            }
            else
                at = natural;
            at += (uint64_t)dl.getTypeAllocSize(ft);
        }
        // Clang's data can end past the last stored field: an empty [[no_unique_address]]
        // member that may not share its address with a same-typed one (join_view's caches).
        const uint64_t tail = !r.isPacked && r.alignBytes != 0
                && r.sizeBytes > llvm::alignTo(at, r.alignBytes)
            ? r.sizeBytes - at : 0;
        if (!padded && tail == 0) return;
        auto padding = [](uint64_t bytes) {
            DeclTypeAndValue pad;
            pad.TypeName = "u8";
            pad.ConstArraySize = bytes;
            return pad;
        };
        std::vector<DeclTypeAndValue> out;
        out.reserve(fields.size() + 1);
        for (size_t i = 0; i < fields.size(); ++i)
        {
            if (gaps[i] != 0) out.push_back(padding(gaps[i]));
            out.push_back(std::move(fields[i]));
        }
        if (tail != 0) out.push_back(padding(tail));
        fields.swap(out);
    }

std::string LLVMBackend::VerifyImportedRecordLayout(const CRecordEntry& r)
{
        std::string mismatch;
        auto it = dataStructures.find(r.name);
        if (it == dataStructures.end() || it->second.StructType == nullptr) return mismatch;
        llvm::StructType* st = it->second.StructType;
        if (st->isOpaque() || !st->isSized()) return mismatch;
        if (r.sizeBytes == 0) return mismatch;   // clang reported no layout (opaque forward declaration)

        const llvm::DataLayout& dl = module->getDataLayout();
        uint64_t size = (uint64_t)dl.getTypeAllocSize(st);
        uint64_t align = std::max<uint64_t>(dl.getABITypeAlign(st).value(),
                                            it->second.UserRequestedAlignment);
        auto refuse = [&](const std::string& detail) {
            mismatch = "layout is not representable: " + detail;
            return mismatch;
        };
        if (size != r.sizeBytes)
            return refuse(std::format("cflat lays it out as {} bytes, clang as {}", size, r.sizeBytes));
        if (align != r.alignBytes)
            return refuse(std::format("cflat aligns it to {}, clang to {}", align, r.alignBytes));
        for (const auto& f : it->second.StructFields)
            if (auto anon = cxxAnonLayoutRefusals_.find(f.TypeName); anon != cxxAnonLayoutRefusals_.end())
                return refuse(std::format("anonymous member '{}': {}", f.VariableName, anon->second));
        if (r.isUnion)
        {
            for (const auto& cf : r.fields)
            {
                if (!cf.isBitfield || cf.name.empty()) continue;
                auto bit = std::find_if(it->second.Bitfields.begin(), it->second.Bitfields.end(),
                    [&](const BitfieldInfo& b) { return b.Name == cf.name; });
                if (bit == it->second.Bitfields.end())
                    return refuse(std::format("bitfield '{}' was not recorded in cflat", cf.name));
                if (bit->BitOffset != cf.bitOffset)
                    return refuse(std::format("bitfield '{}' sits at bit {} in cflat and bit {} in clang",
                                              cf.name, bit->BitOffset, cf.bitOffset));
            }
            return mismatch;  // non-bitfield union members all start at offset 0
        }

        const llvm::StructLayout* sl = dl.getStructLayout(st);
        // Compare absolute BIT positions: clang's byte offset of a bitfield is its bit offset / 8,
        // which lands inside the storage unit for any bit past the first byte.
        auto checkBitfield = [&](const CRecordFieldEntry& cf, size_t* elem) -> bool {
            if (cf.name.empty()) return true;  // unnamed bitfields only reserve storage
            auto bit = std::find_if(it->second.Bitfields.begin(), it->second.Bitfields.end(),
                                    [&](const BitfieldInfo& b) { return b.Name == cf.name; });
            if (bit == it->second.Bitfields.end())
            {
                refuse(std::format("bitfield '{}' was not recorded in cflat", cf.name));
                return false;
            }
            if (bit->StorageFieldIndex >= st->getNumElements())
            {
                refuse(std::format("bitfield '{}' has an invalid storage slot", cf.name));
                return false;
            }
            const uint64_t bitAt = sl->getElementOffset(bit->StorageFieldIndex) * 8 + bit->BitOffset;
            if (bitAt != cf.bitOffset)
            {
                refuse(std::format("bitfield '{}' sits at bit {} in cflat and bit {} in clang",
                                   cf.name, bitAt, cf.bitOffset));
                return false;
            }
            if (elem != nullptr) *elem = std::max<size_t>(*elem, bit->StorageFieldIndex + 1);
            return true;
        };

        if (it->second.CxxOffsetLayout && !it->second.Bitfields.empty())
        {
            // Physical slots come first and promoted/zero-size semantic fields are offset-mapped.
            const auto& data = it->second;
            if (data.CxxFieldOffsets.size() != data.StructFields.size()
                || data.CxxFieldElements.size() != data.StructFields.size())
                return refuse("zero-size field offset map does not match the recorded field list");
            for (const auto& cf : r.fields)
            {
                if (cf.isBitfield)
                {
                    if (!checkBitfield(cf, nullptr)) return mismatch;
                    continue;
                }
                size_t j = 0;
                while (j < data.StructFields.size() && (data.StructFields[j].IsBitfield
                        || data.StructFields[j].VariableName != cf.name)) ++j;
                if (cf.name.empty() || j == data.StructFields.size())
                    return refuse(std::format("field '{}' was not recorded in cflat", cf.name));
                if (cf.offsetBytes != data.CxxFieldOffsets[j])
                    return refuse(std::format("field '{}' offset map is {}, clang reports {}",
                        cf.name, data.CxxFieldOffsets[j], cf.offsetBytes));
                const unsigned element = data.CxxFieldElements[j];
                if (cf.isZeroSize || cf.isPromoted)
                {
                    if (element != std::numeric_limits<unsigned>::max())
                        return refuse(std::format("field '{}' has unexpected physical storage", cf.name));
                    if (cf.offsetBytes > r.sizeBytes
                        || (cf.isPromoted && cf.sizeBytes > r.sizeBytes - cf.offsetBytes))
                        return refuse(std::format("field '{}' lies past the record", cf.name));
                    continue;
                }
                if (element >= st->getNumElements() || sl->getElementOffset(element) != cf.offsetBytes)
                    return refuse(std::format("field '{}' does not sit at clang's byte {}",
                        cf.name, cf.offsetBytes));
            }
            return mismatch;
        }

        if (it->second.CxxOffsetLayout)
        {
            const auto& data = it->second;
            if (data.CxxFieldOffsets.size() != data.StructFields.size()
                || data.CxxFieldElements.size() != data.StructFields.size())
                return refuse("zero-size field offset map does not match the recorded field list");
            const llvm::StructLayout* byteLayout = dl.getStructLayout(st);
            for (const auto& field : r.fields)
            {
                if (field.isBitfield)
                {
                    if (field.bitWidth == 0 || field.name.empty()) continue;
                    if (!checkBitfield(field, nullptr)) return mismatch;
                    continue;
                }
                size_t i = 0;
                while (i < data.StructFields.size()
                    && data.StructFields[i].VariableName != field.name) ++i;
                if (field.name.empty() || i == data.StructFields.size())
                    return refuse(std::format("field '{}' was not recorded in cflat", field.name));
                if (field.offsetBytes != data.CxxFieldOffsets[i])
                    return refuse(std::format("field '{}' offset map is {}, clang reports {}",
                        field.name, data.CxxFieldOffsets[i], field.offsetBytes));
                const unsigned element = data.CxxFieldElements[i];
                if (field.isZeroSize || field.isPromoted)
                {
                    if (element != std::numeric_limits<unsigned>::max())
                        return refuse(std::format("field '{}' has unexpected physical storage", field.name));
                    if (field.offsetBytes > r.sizeBytes
                        || (field.isPromoted && field.sizeBytes > r.sizeBytes - field.offsetBytes))
                        return refuse(std::format("field '{}' lies past the record", field.name));
                    continue;
                }
                if (element >= st->getNumElements())
                    return refuse(std::format("field '{}' has an invalid physical slot", field.name));
                const uint64_t actual = byteLayout->getElementOffset(element);
                if (actual != field.offsetBytes)
                    return refuse(std::format("field '{}' sits at byte {} in cflat and byte {} in clang",
                        field.name, actual, field.offsetBytes));
            }
            return mismatch;
        }

        const auto& decl = it->second.StructFields;
        size_t elem = 0;
        for (const auto& cf : r.fields)
        {
            if (cf.isBitfield)
            {
                if (!checkBitfield(cf, &elem)) return mismatch;
                continue;
            }
            // Skip the synthetic padding slots InsertCxxLayoutPadding added.
            while (elem < decl.size() && decl[elem].VariableName.empty()) ++elem;
            if (elem >= decl.size() || elem >= st->getNumElements()) return mismatch;
            uint64_t off = sl->getElementOffset((unsigned)elem);
            if (off != cf.offsetBytes)
                return refuse(std::format("field '{}' sits at byte {} in cflat and byte {} in clang",
                                          cf.name, off, cf.offsetBytes));
            ++elem;
        }
        return mismatch;
    }

bool LLVMBackend::InsertCBitfieldLayoutPadding(const CRecordEntry& r,
                                               std::vector<DeclTypeAndValue>& fields,
                                               std::vector<BitfieldInfo>& bitfields)
{
        auto candidateFields = fields;
        auto candidateBitfields = bitfields;
        if (!TryInsertCBitfieldLayoutPadding(r, candidateFields, candidateBitfields)) return false;
        fields.swap(candidateFields);
        bitfields.swap(candidateBitfields);
        return true;
    }

bool LLVMBackend::TryInsertCBitfieldLayoutPadding(const CRecordEntry& r,
                                                  std::vector<DeclTypeAndValue>& fields,
                                                  std::vector<BitfieldInfo>& bitfields)
{
        if (r.isUnion || fields.empty()) return false;
        const llvm::DataLayout& dl = module->getDataLayout();
        if (!r.isCxx && !r.isPacked && !targetWindows_)
        {
            uint64_t naturalAlign = 1;
            for (const auto& field : fields)
                if (llvm::Type* type = GetType(field); type != nullptr && type->isSized())
                    naturalAlign = std::max<uint64_t>(naturalAlign, GetFieldSlotAlignment(field, type));
            if (r.alignBytes > naturalAlign) return false;
        }
        std::vector<uint64_t> desired(fields.size());
        std::vector<uint64_t> storageStart(fields.size(), std::numeric_limits<uint64_t>::max());
        std::vector<bool> matchedBitfields(r.fields.size(), false);
        for (const auto& bf : bitfields)
        {
            if (bf.StorageFieldIndex >= fields.size()) return false;
            auto cf = std::find_if(r.fields.begin(), r.fields.end(), [&](const CRecordFieldEntry& f) {
                return f.isBitfield && f.name == bf.Name;
            });
            if (cf == r.fields.end()) return false;
            matchedBitfields[static_cast<size_t>(cf - r.fields.begin())] = true;
            auto& start = storageStart[bf.StorageFieldIndex];
            start = std::min(start, cf->bitOffset / 8);
        }
        for (size_t i = 0; i < fields.size(); ++i)
        {
            if (!fields[i].IsBitfieldStorage
                || storageStart[i] != std::numeric_limits<uint64_t>::max()) continue;
            auto cf = r.fields.begin();
            while (cf != r.fields.end())
            {
                const size_t index = static_cast<size_t>(cf - r.fields.begin());
                if (cf->isBitfield && cf->name.empty() && cf->bitWidth != 0
                    && !matchedBitfields[index]) break;
                ++cf;
            }
            if (cf == r.fields.end()) return false;
            matchedBitfields[static_cast<size_t>(cf - r.fields.begin())] = true;
            storageStart[i] = cf->bitOffset / 8;
        }
        for (size_t i = 0; i < fields.size(); ++i)
        {
            if (!fields[i].IsBitfieldStorage) continue;
            unsigned usedBits = 0;
            for (const auto& bf : bitfields)
            {
                if (bf.StorageFieldIndex != i) continue;
                auto cf = std::find_if(r.fields.begin(), r.fields.end(), [&](const CRecordFieldEntry& f) {
                    return f.isBitfield && f.name == bf.Name;
                });
                if (cf == r.fields.end() || cf->bitOffset < storageStart[i] * 8) return false;
                usedBits = std::max<unsigned>(usedBits,
                    static_cast<unsigned>(cf->bitOffset - storageStart[i] * 8) + cf->bitWidth);
            }
            if (usedBits != 0)
            {
                if (!r.isPacked && !targetWindows_)
                {
                    fields[i].TypeName = "u8";
                    fields[i].ConstArraySize = (usedBits + 7) / 8;
                }
                else
                {
                    fields[i].TypeName = usedBits <= 8 ? "u8" : usedBits <= 16 ? "u16"
                        : usedBits <= 32 ? "u32" : usedBits <= 64 ? "u64" : fields[i].TypeName;
                }
            }
        }

        for (size_t i = 0; i < fields.size(); ++i)
        {
            if (fields[i].IsBitfieldStorage)
            {
                if (storageStart[i] == std::numeric_limits<uint64_t>::max()) return false;
                desired[i] = storageStart[i];
                continue;
            }
            auto cf = std::find_if(r.fields.begin(), r.fields.end(), [&](const CRecordFieldEntry& f) {
                return !f.isBitfield && !f.name.empty() && f.name == fields[i].VariableName;
            });
            if (cf == r.fields.end()) return false;
            desired[i] = cf->offsetBytes;
        }

        std::vector<DeclTypeAndValue> out;
        out.reserve(fields.size() * 2);
        std::vector<unsigned> newIndices(fields.size());
        uint64_t at = 0;
        for (size_t i = 0; i < fields.size(); ++i)
        {
            llvm::Type* ft = GetType(fields[i]);
            if (ft == nullptr || !ft->isSized()) return false;
            const uint64_t natural = r.isPacked
                ? at
                : llvm::alignTo(at, GetFieldSlotAlignment(fields[i], ft));
            if (desired[i] < natural) return false;
            if (desired[i] > natural)
            {
                DeclTypeAndValue pad;
                pad.TypeName = "u8";
                pad.ConstArraySize = desired[i] - natural;
                out.push_back(std::move(pad));
            }
            at = desired[i];
            newIndices[i] = static_cast<unsigned>(out.size());
            out.push_back(fields[i]);
            at += static_cast<uint64_t>(dl.getTypeAllocSize(ft));
        }
        // MS ABI keeps a packed record's last bitfield unit at its declared size; pad to clang's size.
        if (r.isPacked && r.sizeBytes > at)
        {
            DeclTypeAndValue pad;
            pad.TypeName = "u8";
            pad.ConstArraySize = r.sizeBytes - at;
            out.push_back(std::move(pad));
        }
        for (auto& bf : bitfields)
        {
            const unsigned oldIndex = bf.StorageFieldIndex;
            const auto cf = std::find_if(r.fields.begin(), r.fields.end(), [&](const CRecordFieldEntry& f) {
                return f.isBitfield && f.name == bf.Name;
            });
            if (cf == r.fields.end() || cf->bitOffset < storageStart[oldIndex] * 8) return false;
            bf.StorageFieldIndex = newIndices[oldIndex];
            bf.BitOffset = static_cast<unsigned>(cf->bitOffset - storageStart[oldIndex] * 8);
        }
        fields.swap(out);
        return true;
    }

// An opaque, correctly sized and aligned stand-in for a C++ field whose type cflat cannot map.
// Use an integer array for the bytes and carry over-alignment separately.
bool LLVMBackend::MakeOpaqueFieldBlob(const CRecordFieldEntry& f, DeclTypeAndValue& out) const
{
        if (f.sizeBytes == 0 || f.alignBytes == 0) return false;
        uint64_t unit = std::min<uint64_t>(f.alignBytes, 8);
        while (unit > 1 && f.sizeBytes % unit != 0) unit /= 2;
        out = DeclTypeAndValue{};
        out.TypeName = unit == 8 ? "u64" : unit == 4 ? "u32" : unit == 2 ? "u16" : "u8";
        out.ConstArraySize = f.sizeBytes / unit;
        if (f.alignBytes > 8) out.UserAlignValue = f.alignBytes;
        out.VariableName = f.name;
        out.IsAnonymousMember = f.isAnonymousMember;
        MarkCxxDeclaredConstField(out, f.isConst);
        out.IsCxxMutableField = f.isMutable;
        return true;
}

void LLVMBackend::RegisterGeneratedCxxOverrideNames(const std::string& typeName,
                                                     const std::set<std::string>& names)
{
        auto it = generatedCxxRecords_.find(typeName);
        if (it != generatedCxxRecords_.end()) it->second.overrideNames = names;
}

/*
 * The record a BY-VALUE field names, normalized to the spelling records are keyed on. Empty for a
 * pointer, a reference or a function type: those need no layout, so they create no ordering edge.
 */
std::string LLVMBackend::ValueFieldRecordKey(const std::string& ctype)
{
        std::string s = ctype;
        if (s.find('(') != std::string::npos) return {};
        if (auto br = s.find('['); br != std::string::npos) s.erase(br);
        if (s.find('*') != std::string::npos || s.find('&') != std::string::npos) return {};
        auto trim = [](std::string& t) {
            while (!t.empty() && std::isspace((unsigned char)t.back())) t.pop_back();
            const size_t a = t.find_first_not_of(" \t");
            if (a == std::string::npos) t.clear();
            else if (a > 0) t.erase(0, a);
        };
        trim(s);
        for (bool peeled = true; peeled; )
        {
            peeled = false;
            for (const char* w : { "const ", "volatile ", "struct ", "class ", "union ", "enum " })
                if (s.rfind(w, 0) == 0) { s.erase(0, std::strlen(w)); peeled = true; break; }
            trim(s);
        }
        if (s.empty()) return {};
        return SqueezeCxxSpelling(s);
}

void LLVMBackend::RegisterCxxRecordShell(const CRecordEntry& r, const std::string& fileForLsp)
{
        if (r.name.empty()) return;
        NoteCxxForeignNamespace(r.name);
        if (activeCxxRequestGroup_ != nullptr)
            NoteCxxTypeOwner(r.name, activeCxxRequestGroup_->primary);
        if (r.specialMembersPending && activeCxxRequestGroup_ != nullptr)
        {
            cxxSpecialMemberOwner_[r.name] = activeCxxRequestGroup_->primary;
            if (const std::string key = ValueFieldRecordKey(r.canonicalCtype); !key.empty())
                cxxPendingSpecialBySpelling_.emplace(key, r.name);
        }
        for (size_t pos = 0; (pos = r.name.find('.', pos)) != std::string::npos; ++pos)
            RegisterNamespace(r.name.substr(0, pos));
        if (dataStructures.find(r.name) == dataStructures.end())
            CreateStructType(r.name, {});
        cxxRecords_.insert(r.name);
        if (r.isTriviallyRelocatable) cxxTriviallyRelocatableRecords_.insert(r.name);
        const bool stdValueRecord = r.name.starts_with("std.pair$")
                                  || r.name.starts_with("std.optional$")
                                  || r.name.starts_with("std.tuple$");
        if (r.isTriviallyCopyable || (stdValueRecord && r.hasTrivialDtor))
            cxxTriviallyCopyableRecords_.insert(r.name);
        else if (!r.isUnion)
            cxxNontrivialRecords_.insert(r.name);
        StoreCxxRecordEntry(r.name, r);
        pendingCxxRecordProjections_[r.name] = fileForLsp;
        // Same spelling maps RegisterCxxClassMembers builds (identity keys: RegisterCRecords).
        RememberCxxRecordSpellings(r);
        if (auto* s = GetSymbolSink())
            s->Register(SymbolKind::Struct, r.name, fileForLsp, r.line, r.col < 0 ? 0 : r.col,
                        (r.isUnion ? "union " : "class ")
                            + SpellType(*this, TypeAndValue{ .TypeName = r.name }));
}

void LLVMBackend::EnsureCxxRecordLayoutsForMemberSignatures(const CRecordEntry& record,
                                                             const std::string& memberFilter)
{
        auto ensure = [&](const std::string& spelling, bool allowPointerRequest) {
            TypeAndValue type;
            bool mapped = MapCTypeToTypeAndValue(spelling, type, true);
            // std::function specializations are requested by the lazy std::function bind under
            // their closure identity; a spelling-derived identity here would be a second type.
            const size_t templateClose = spelling.rfind('>');
            auto pointerCvRefSuffixOnly = [&]() {
                if (templateClose == std::string::npos) return false;
                for (size_t i = templateClose + 1; i < spelling.size(); ++i)
                    if (spelling[i] != '*' && spelling[i] != '&'
                        && !std::isspace((unsigned char)spelling[i]))
                    {
                        // cv qualifiers are accepted as complete words only.
                        const std::string_view tail(spelling.data() + i, spelling.size() - i);
                        if (!tail.starts_with("const") && !tail.starts_with("volatile")) return false;
                        if (tail.starts_with("const") && tail.size() > 5
                            && !std::isspace((unsigned char)tail[5]) && tail[5] != '*' && tail[5] != '&')
                            return false;
                        if (tail.starts_with("volatile") && tail.size() > 8
                            && !std::isspace((unsigned char)tail[8]) && tail[8] != '*' && tail[8] != '&')
                            return false;
                        i += tail.starts_with("const") ? 4 : 7;
                    }
                return true;
            };
            const bool pointerToTemplateSpecialization = templateClose != std::string::npos
                && spelling.find('<') != std::string::npos
                && spelling.find('*', templateClose) != std::string::npos
                && pointerCvRefSuffixOnly();
            const bool mappedAsOpaquePointer = mapped && type.Pointer
                && (type.TypeName.empty() || type.TypeName == "void");
            std::string topLevel;
            int templateDepth = 0;
            for (char ch : spelling)
            {
                if (ch == '<') ++templateDepth;
                else if (ch == '>') --templateDepth;
                else if (templateDepth == 0) topLevel += ch;
            }
            const bool pointerSpelling = topLevel.find('*') != std::string::npos;
            const bool referenceToTemplateSpecialization = templateClose != std::string::npos
                && spelling.find('<') != std::string::npos
                && topLevel.find('&') != std::string::npos
                && topLevel.find("&&") == std::string::npos
                && pointerCvRefSuffixOnly();
            bool hasPointerRefTemplateArgument = false;
            std::vector<bool> nestedTemplateInArgument;
            for (char ch : spelling)
            {
                if (ch == '<')
                {
                    if (!nestedTemplateInArgument.empty())
                        nestedTemplateInArgument.back() = true;
                    nestedTemplateInArgument.push_back(false);
                }
                else if (ch == '>')
                {
                    if (!nestedTemplateInArgument.empty()) nestedTemplateInArgument.pop_back();
                }
                else if (ch == ',' && !nestedTemplateInArgument.empty())
                    nestedTemplateInArgument.back() = false;
                // A '&' after a nested template (valarray's `const valarray<T>&` operands) stays
                // opaque; a '*' always counts (deque<vector<int>>::iterator).
                else if ((ch == '*' || ch == '&') && !nestedTemplateInArgument.empty()
                         && (ch == '*' || !nestedTemplateInArgument.back()))
                    hasPointerRefTemplateArgument = true;
            }
            const bool byValueTemplate = templateClose != std::string::npos && !pointerSpelling
                && topLevel.find('&') == std::string::npos
                && hasPointerRefTemplateArgument;
            const std::string valueSpelling = CxxMemberValueSpelling(spelling);
            std::string stdFunctionIdentitySpelling = spelling;
            for (bool changed = true; changed; )
            {
                changed = false;
                while (!stdFunctionIdentitySpelling.empty()
                       && std::isspace((unsigned char)stdFunctionIdentitySpelling.back()))
                    stdFunctionIdentitySpelling.pop_back();
                if (!stdFunctionIdentitySpelling.empty()
                    && (stdFunctionIdentitySpelling.back() == '*'
                        || stdFunctionIdentitySpelling.back() == '&'))
                {
                    stdFunctionIdentitySpelling.pop_back();
                    changed = true;
                    continue;
                }
                for (const char* cv : { "const", "volatile" })
                {
                    const size_t n = std::strlen(cv);
                    if (stdFunctionIdentitySpelling.size() > n
                        && stdFunctionIdentitySpelling.compare(
                            stdFunctionIdentitySpelling.size() - n, n, cv) == 0
                        && std::isspace((unsigned char)stdFunctionIdentitySpelling[
                            stdFunctionIdentitySpelling.size() - n - 1]))
                    {
                        stdFunctionIdentitySpelling.erase(stdFunctionIdentitySpelling.size() - n);
                        changed = true;
                        break;
                    }
                }
            }
            const bool stdFunctionIdentity = IsTopLevelStdFunctionSpelling(stdFunctionIdentitySpelling);
            const bool canRequest = allowPointerRequest || !pointerSpelling;
            bool deferredPointerReturn = false;
            if (allowPointerRequest && pointerToTemplateSpecialization && mappedAsOpaquePointer
                && !memberFilter.empty() && !stdFunctionIdentity)
            {
                const std::string identity = CanonicalCxxForeignIdentity(valueSpelling);
                auto owner = cxxTypeOwnerGroup_.find(record.name);
                if (!identity.empty() && owner != cxxTypeOwnerGroup_.end())
                {
                    CxxRequestGroup group = MakeCxxClassRequestGroup(owner->second, record.name);
                    if (!group.headers.empty())
                    {
                        if (dataStructures.find(identity) == dataStructures.end())
                            CreateStructType(identity, {});
                        for (size_t pos = 0; (pos = identity.find('.', pos)) != std::string::npos; ++pos)
                            RegisterNamespace(identity.substr(0, pos));
                        NoteCxxForeignNamespace(identity);
                        deferredCxxPointerPointees_.try_emplace(identity,
                            DeferredCxxPointerPointee{ owner->second, valueSpelling });
                        cxxForeignTypeSpellings_.try_emplace(SqueezeCxxSpelling(valueSpelling), identity);
                        cxxCflatToCxxSpelling_.try_emplace(identity, valueSpelling);
                        cxxTypeOwnerGroup_.try_emplace(identity, owner->second);
                        cxxRecords_.insert(identity);
                        deferredPointerReturn = true;
                    }
                }
            }
            if (!deferredPointerReturn && canRequest && (!mapped
                               || ((pointerToTemplateSpecialization || byValueTemplate)
                                   && mappedAsOpaquePointer))
                && !memberFilter.empty() && !stdFunctionIdentity
                && (byValueTemplate
                    || (allowPointerRequest && referenceToTemplateSpecialization)
                    || (spelling.find('*') == std::string::npos
                        && spelling.find('&') == std::string::npos)
                    || pointerToTemplateSpecialization))
            {
                const std::string identity = CanonicalCxxForeignIdentity(valueSpelling);
                auto owner = cxxTypeOwnerGroup_.find(record.name);
                if (valueSpelling.find('<') != std::string::npos && !identity.empty()
                    && owner != cxxTypeOwnerGroup_.end())
                {
                    CxxRequestGroup group = MakeCxxClassRequestGroup(owner->second, record.name);
                    if (!group.headers.empty())
                    {
                        CxxRequestGroupScope groupScope(*this, &group);
                        std::string error;
                        RequestCxxForeignType(identity, valueSpelling, error,
                                              /*needDefinitions*/ true,
                                              /*explicitInstantiation*/ true);
                        mapped = MapCTypeToTypeAndValue(spelling, type, true);
                    }
                }
            }
            // A `const T&` / `T&` crosses as an alias of T, whose by-value shape needs T laid out;
            // a specialization known but still pending would refuse the overload, order-dependently.
            if (mapped && type.Pointer && !type.ElemPointer && !type.IsFunctionPointer
                && !type.TypeName.empty() && type.TypeName != "void"
                && pendingCxxRecordProjections_.count(type.TypeName) != 0
                && !pointerSpelling && topLevel.find('&') != std::string::npos
                && topLevel.find("&&") == std::string::npos)
                EnsureCxxRecordProjected(type.TypeName, false);
            if (!mapped
                || type.Pointer || type.ElemPointer)
                return;
            if (pendingCxxRecordProjections_.count(type.TypeName) != 0
                || pendingCxxMemberProjections_.count(type.TypeName) != 0)
                EnsureCxxRecordProjected(type.TypeName, false);
            if (memberFilter != "__ctor" && memberFilter != "__dtor"
                && memberFilter != "__copy_move_ctor"
                && pendingCxxMemberProjections_.count(type.TypeName) != 0)
                EnsureCxxMemberProjected(type.TypeName, "__ctor");
        };
        for (const auto& member : record.members)
        {
            if (!memberFilter.empty()
                && !((memberFilter == "__ctor"
                      && member.kind == cflat_cinterop::RawCxxMember::Constructor)
                     || (memberFilter == "__copy_move_ctor"
                         && member.kind == cflat_cinterop::RawCxxMember::Constructor
                         && (member.isCopyCtor || member.isMoveCtor))
                     || (memberFilter == "__dtor"
                         && member.kind == cflat_cinterop::RawCxxMember::Destructor)
                     || member.name == memberFilter))
                continue;
            ensure(member.retType, !memberFilter.empty());
            for (const auto& param : member.paramTypes) ensure(param, false);
        }
        if (memberFilter.empty() || memberFilter == "__ctor")
            for (const auto& ctor : record.ctorTemplates)
                for (const auto& param : ctor.paramTypes) ensure(param, false);
}

bool LLVMBackend::RegisterCxxMembersForProjectedRecord(const std::string& typeName)
{
        const std::string stableTypeName = typeName;
        auto entry = cxxRecordEntries_.find(stableTypeName);
        if (entry == cxxRecordEntries_.end()) return false;
        auto pending = pendingCxxMemberProjections_.find(stableTypeName);
        if (pending == pendingCxxMemberProjections_.end()) return true;
        const CRecordEntry record = entry->second;
        const std::string file = pending->second;
        for (const auto& base : record.bases) EnsureCxxRecordProjected(base.name, true);
        EnsureCxxRecordLayoutsForMemberSignatures(record);
        const auto layout = dataStructures.find(stableTypeName);
        const bool laidOut = layout != dataStructures.end() && layout->second.StructType != nullptr
            && !layout->second.StructType->isOpaque() && layout->second.StructType->isSized();
        const bool oldRegistering = registeringCxxProjection_;
        const bool oldMembers = registeringCxxProjectionMembers_;
        registeringCxxProjection_ = true;
        registeringCxxProjectionMembers_ = true;
        RegisterCxxClassMembers(record, file);
        if (laidOut)
        {
            RegisterCxxInheritedMembers(record);
            for (int round = 0; round < 8; ++round)
                if (!RegisterCxxInheritedMembers(record)) break;
            if (cxxNontrivialRecords_.count(stableTypeName) != 0)
                GetOrCreateCxxClassDestructor(stableTypeName);
        }
        registeringCxxProjection_ = oldRegistering;
        registeringCxxProjectionMembers_ = oldMembers;
        pendingCxxMemberProjections_.erase(stableTypeName);
        return true;
}

bool LLVMBackend::CxxClassHasMemberNamed(const std::string& typeName, const std::string& name)
{
        std::set<std::string> visited;
        std::function<bool(const std::string&)> lookup = [&](const std::string& type) {
            if (!visited.insert(type).second) return false;
            EnsureCxxRecordProjected(type, false);
            auto it = cxxRecordEntries_.find(type);
            if (it == cxxRecordEntries_.end()) return false;
            const CRecordEntry& record = it->second;
            for (const auto& member : record.members)
                if (member.name == name) return true;
            for (const auto& field : record.fields)
                if (field.name == name) return true;
            for (const auto& var : record.staticVars)
                if (var.name == name) return true;
            if (HasCxxFunctionTemplateMember(type, name)) return true;
            const std::vector<cflat_cinterop::RawCxxBase> bases = record.bases;
            for (const auto& base : bases)
                if (lookup(base.name)) return true;
            return false;
        };
        return lookup(typeName);
}

bool LLVMBackend::CxxClassHasScopeName(const std::string& typeName, const std::string& name)
{
        // scopeNames already folds in the bases (extraction walks them), so one record suffices.
        EnsureCxxRecordProjected(typeName, false);
        auto it = cxxRecordEntries_.find(typeName);
        if (it == cxxRecordEntries_.end()) return false;
        const auto& names = it->second.scopeNames;
        return std::find(names.begin(), names.end(), name) != names.end();
}

bool LLVMBackend::EnsureCxxMemberProjected(const std::string& typeName,
                                           const std::string& memberName)
{
        const std::string stableTypeName = typeName;
        const std::string stableMemberName = memberName;
        if (!RequestDeferredCxxPointerPointee(stableTypeName)) return false;
        const bool projected = EnsureCxxMemberProjectedImpl(stableTypeName, stableMemberName);
        if (projected) RetryLazyNestedCxxMemberRefusal(stableTypeName, stableMemberName);
        return projected;
}

bool LLVMBackend::RequestDeferredCxxPointerPointee(const std::string& typeName)
{
        auto deferred = deferredCxxPointerPointees_.find(typeName);
        if (deferred == deferredCxxPointerPointees_.end()) return true;
        const DeferredCxxPointerPointee request = deferred->second;
        deferredCxxPointerPointees_.erase(deferred);
        CxxRequestGroup group = MakeCxxClassRequestGroup(request.ownerGroup, typeName);
        if (group.headers.empty())
        {
            LogError(std::format("Could not request deferred C++ pointee '{}'.", typeName));
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        std::string error;
        if (!RequestCxxForeignType(typeName, request.spelling, error,
                                   /*needDefinitions*/ true,
                                   /*explicitInstantiation*/ true))
        {
            if (!error.empty()) LogError(error);
            return false;
        }
        return true;
}

/*
 * The fallback binds no member body clang did not emit yet, so an inline template operator=
 * (unique_ptr, list) stays refused "no definition" until a use requests it, as a member call
 * does. The incremental executor's demand pass needs no retry.
 */
void LLVMBackend::EnsureCxxAssignmentProjected(const std::string& typeName)
{
        EnsureCxxMemberProjected(typeName, "operator=");
        if (UseCxxIncrementalRequests()) return;
        if (const auto* info = GetCxxClassInfo(typeName);
            info != nullptr && info->refusedMembers.count("operator=") != 0)
            TryBindRefusedCxxMember(typeName, "operator=");
}

void LLVMBackend::RetryLazyNestedCxxMemberRefusal(const std::string& typeName,
                                                  const std::string& memberName)
{
        auto recordIt = cxxRecordEntries_.find(typeName);
        if (recordIt == cxxRecordEntries_.end()) return;
        using Member = cflat_cinterop::RawCxxMember;
        const auto& members = recordIt->second.members;
        /*
         * Top-level parameter cv is not part of the C++ function type: `const int` == `int`,
         * `int *const` == `int *`; pointee cv and references stay distinct.
         */
        auto stripTopLevelCv = [](std::string s) {
            auto trim = [](std::string& t) {
                while (!t.empty() && t.back() == ' ') t.pop_back();
                while (!t.empty() && t.front() == ' ') t.erase(0, 1);
            };
            auto endsWithWord = [](const std::string& t, const char* w) {
                const size_t n = std::strlen(w);
                if (t.size() < n || t.compare(t.size() - n, n, w) != 0) return false;
                const char before = t.size() == n ? ' ' : t[t.size() - n - 1];
                return before == ' ' || before == '*';
            };
            trim(s);
            bool strippedTrailing = false;
            for (const char* w : {"const", "volatile", "const", "volatile"})
                if (endsWithWord(s, w)) { s.resize(s.size() - std::strlen(w)); trim(s); strippedTrailing = true; }
            if (strippedTrailing) return s;
            int depth = 0;
            for (char c : s)
            {
                if (c == '<' || c == '(' || c == '[') ++depth;
                else if (c == '>' || c == ')' || c == ']') --depth;
                if ((c == '*' || c == '&' || c == '(' || c == '[') && (depth == 0 || c == '(' || c == '['))
                    return s;
            }
            for (bool again = true; again;)
            {
                again = false;
                for (const char* w : {"const ", "volatile "})
                    if (s.rfind(w, 0) == 0) { s.erase(0, std::strlen(w)); trim(s); again = true; }
            }
            return s;
        };
        auto explicitParamsEqual = [&](const Member& a, const Member& b) {
            if (a.paramTypes.size() != b.paramTypes.size()) return false;
            for (size_t i = 1; i < a.paramTypes.size(); ++i)
                if (stripTopLevelCv(a.paramTypes[i]) != stripTopLevelCv(b.paramTypes[i])) return false;
            return true;
        };
        /*
         * Every refused signature of the name counts, each by the extractor's structural fact.
         * Without the call's arguments, a refused non-const overload is selectable only where it
         * ties a bound const sibling on every argument and wins on the object (bitset::operator[]).
         */
        std::set<std::string> wanted;
        for (const Member& refused : members)
        {
            if (refused.name != memberName || refused.kind != Member::Instance
                || refused.bindRefusal.empty() || refused.lazyNestedSpelling.empty()
                || refused.isConst || refused.paramTypes.empty())
                continue;
            const bool beatsBoundSibling = std::any_of(members.begin(), members.end(),
                [&](const Member& bound) {
                    return &bound != &refused && bound.name == memberName
                        && bound.kind == Member::Instance && bound.isConst
                        && bound.bindRefusal.empty() && !bound.isDeleted
                        && bound.access == cflat_cinterop::AccessPublic
                        && explicitParamsEqual(bound, refused);
                });
            if (!beatsBoundSibling) continue;
            if (cxxLazyNestedRetried_.insert(typeName + '\x1f' + memberName + '\x1f'
                                             + refused.lazyNestedSpelling).second)
                wanted.insert(refused.lazyNestedSpelling);
        }
        if (!wanted.empty())
            TryBindRefusedCxxMember(typeName, memberName, static_cast<size_t>(-1), &wanted);
}

bool LLVMBackend::EnsureCxxMemberProjectedImpl(const std::string& typeName,
                                               const std::string& memberName)
{
        const std::string stableTypeName = typeName;
        const std::string stableMemberName = memberName;
        if (stableMemberName.empty()) return false;
        // Dot sees the unique_ptr's own members first; project to the pointee only for names
        // it does not own (`->` follows operator-> in the postfix listener).
        if (stableTypeName.starts_with("std.unique_ptr$"))
            if (const std::string pointee = CxxUniquePtrPointee(stableTypeName);
                !pointee.empty() && pointee != stableTypeName
                && !CxxClassHasMemberNamed(stableTypeName, stableMemberName))
                EnsureCxxMemberProjected(pointee, stableMemberName);
        EnsureCxxRecordProjected(stableTypeName, false);
        auto entry = cxxRecordEntries_.find(stableTypeName);
        if (entry == cxxRecordEntries_.end()) return false;
        auto pending = pendingCxxMemberProjections_.find(stableTypeName);
        if (pending == pendingCxxMemberProjections_.end())
        {
            /*
             * Registered eagerly, possibly before its base arrived (MSVC: basic_stringbuf<char>
             * laid out as a basic_stringstream field, basic_streambuf<char> from a later
             * request). Project the name on each known base and clone it now, once per name.
             */
            if (entry->second.bases.empty() || !entry->second.isCxx
                || projectedCxxMemberNames_[stableTypeName].count(stableMemberName) != 0)
                return true;
            const CRecordEntry record = entry->second;
            bool anyBase = false;
            for (const auto& base : record.bases)
                if (const std::string baseRecord = ResolveCxxBaseRecordName(base);
                    !baseRecord.empty() && baseRecord != stableTypeName)
                {
                    EnsureCxxMemberProjected(baseRecord, stableMemberName);
                    anyBase = true;
                }
            if (!anyBase) return true;   // retried once a base record arrives
            projectedCxxMemberNames_[stableTypeName].insert(stableMemberName);
            const auto layout = dataStructures.find(stableTypeName);
            if (cxxClasses_.count(stableTypeName) != 0 && layout != dataStructures.end()
                && layout->second.StructType != nullptr && !layout->second.StructType->isOpaque()
                && layout->second.StructType->isSized())
                RegisterCxxInheritedMembers(record);
            return true;
        }
        if (projectedCxxMemberNames_[stableTypeName].count(stableMemberName) != 0) return true;
        const std::string projectionKey = stableTypeName + '\x1f' + stableMemberName;
        if (!projectingCxxMemberNames_.insert(projectionKey).second) return true;
        struct ProjectionGuard
        {
            std::set<std::string>& active;
            std::string key;
            ~ProjectionGuard() { active.erase(key); }
        } projectionGuard{ projectingCxxMemberNames_, projectionKey };

        const CRecordEntry record = entry->second;
        const std::string file = pending->second;
        auto info = cxxClasses_.find(stableTypeName);
        if (info == cxxClasses_.end())
        {
            const bool oldRegistering = registeringCxxProjection_;
            const bool oldMembers = registeringCxxProjectionMembers_;
            registeringCxxProjection_ = true;
            registeringCxxProjectionMembers_ = false;
            RegisterCxxClassMembers(record, file, "__metadata");
            registeringCxxProjection_ = oldRegistering;
            registeringCxxProjectionMembers_ = oldMembers;
        }

        EnsureCxxRecordLayoutsForMemberSignatures(record, stableMemberName);
        for (const auto& base : record.bases)
        {
            const std::string baseRecord = ResolveCxxBaseRecordName(base);
            EnsureCxxMemberProjected(baseRecord.empty() || baseRecord == stableTypeName
                ? base.name : baseRecord, stableMemberName);
        }
        const bool oldRegistering = registeringCxxProjection_;
        const bool oldMembers = registeringCxxProjectionMembers_;
        registeringCxxProjection_ = true;
        registeringCxxProjectionMembers_ = true;
        RegisterCxxClassMembers(record, file, stableMemberName);
        const auto layout = dataStructures.find(stableTypeName);
        if (layout != dataStructures.end() && layout->second.StructType != nullptr
            && !layout->second.StructType->isOpaque() && layout->second.StructType->isSized())
            RegisterCxxInheritedMembers(record);
        registeringCxxProjection_ = oldRegistering;
        registeringCxxProjectionMembers_ = oldMembers;
        projectedCxxMemberNames_[stableTypeName].insert(stableMemberName);
        return true;
}

void LLVMBackend::EnsureCxxConversionOperatorsProjected(const std::string& typeName)
{
        EnsureCxxRecordProjected(typeName, false);
        std::set<std::string> names;
        std::set<std::string> visited;
        auto collect = [&](auto&& self, const std::string& name) -> void {
            auto record = cxxRecordEntries_.find(name);
            if (record == cxxRecordEntries_.end() || !visited.insert(name).second) return;
            for (const auto& member : Pin(record->second.members))
                if (member.isConversion)
                {
                    names.insert(member.name);
                    TypeAndValue returnType;
                    if (MapCTypeToTypeAndValue(member.retType, returnType, /*cxxBoundary*/ true))
                    {
                        std::string spelling = returnType.IsPrimitive() && !returnType.Pointer
                            ? CanonicalPrimitiveTypeName(ResolveTypeAlias(returnType.TypeName))
                            : SpellType(*this, returnType);
                        names.insert(spelling.empty() ? member.name : "operator " + spelling);
                    }
                    else
                        names.insert(member.name);
                }
            for (const auto& base : record->second.bases)
            {
                const std::string baseName = ResolveCxxBaseRecordName(base);
                if (!baseName.empty()) self(self, baseName);
            }
        };
        collect(collect, typeName);
        for (const auto& name : names) EnsureCxxMemberProjected(typeName, name);
}

// Lay out the C++ record a field holds BY VALUE (directly or as a fixed array element) - the
// dependency edge pass 1b of RegisterCRecords orders an eager batch by.
void LLVMBackend::ProjectCxxByValueFieldRecord(const std::string& ctype)
{
        if (ValueFieldRecordKey(ctype).empty()) return;
        std::string element = ctype;
        if (const size_t bracket = element.find('['); bracket != std::string::npos)
            element.erase(bracket);
        TypeAndValue fieldType;
        if (MapCTypeToTypeAndValue(element, fieldType, true)
            && !fieldType.Pointer && !fieldType.ElemPointer
            && pendingCxxRecordProjections_.count(fieldType.TypeName) != 0)
            EnsureCxxRecordProjected(fieldType.TypeName, false, true);
}

void LLVMBackend::RegisterPendingSyntheticCRecord(const std::string& ctype)
{
        SyntheticCRecordBatch* const batch = syntheticCRecordBatch_;
        if (batch == nullptr) return;
        const std::string key = ValueFieldRecordKey(ctype);
        auto hit = key.empty() ? batch->index.end() : batch->index.find(key);
        if (hit == batch->index.end() || batch->registered[hit->second]) return;
        batch->registered[hit->second] = true;   // before recursing, so a cycle stops here
        std::vector<CRecordEntry> one{ (*batch->records)[hit->second] };
        for (const auto& field : one.front().fields)
        {
            RegisterPendingSyntheticCRecord(field.ctype);
            ProjectCxxByValueFieldRecord(field.ctype);
        }
        const bool oldRegistering = registeringCxxProjection_;
        const bool oldMembers = registeringCxxProjectionMembers_;
        registeringCxxProjection_ = true;
        registeringCxxProjectionMembers_ = true;
        RegisterCRecords(one, batch->file);
        registeringCxxProjection_ = oldRegistering;
        registeringCxxProjectionMembers_ = oldMembers;
}

bool LLVMBackend::EnsureCxxRecordProjected(const std::string& typeName, bool includeMembers,
                                           bool gateSpecialMembersOnly)
{
        auto pending = pendingCxxRecordProjections_.find(typeName);
        if (pending == pendingCxxRecordProjections_.end())
            return !includeMembers || RegisterCxxMembersForProjectedRecord(typeName);
        // The caller's name may live in state this projection grows; keep a private copy.
        const std::string stableTypeName = typeName;
        auto entry = cxxRecordEntries_.find(stableTypeName);
        if (entry == cxxRecordEntries_.end()) return false;
        if (!projectingCxxRecords_.insert(stableTypeName).second) return true;
        if (entry->second.specialMembersPending)
        {
            CompleteCxxRecordSpecialMembers(stableTypeName);
            entry = cxxRecordEntries_.find(stableTypeName);
        }
        CRecordEntry record = entry->second;
        const std::string file = pending->second;
        for (const auto& base : record.bases)
            EnsureCxxRecordProjected(base.name, includeMembers, gateSpecialMembersOnly);
        for (const auto& field : record.fields)
        {
            RegisterPendingSyntheticCRecord(field.ctype);
            ProjectCxxByValueFieldRecord(field.ctype);
        }
        if (includeMembers) EnsureCxxRecordLayoutsForMemberSignatures(record);
        const bool oldRegistering = registeringCxxProjection_;
        const bool oldMembers = registeringCxxProjectionMembers_;
        registeringCxxProjection_ = true;
        registeringCxxProjectionMembers_ = includeMembers;
        std::vector<CRecordEntry> one{ std::move(record) };
        RegisterCRecords(one, file);
        if (!includeMembers)
            RegisterCxxClassMembers(one.front(), file, "__metadata");
        {
            const auto stored = cxxRecordEntries_.insert_or_assign(stableTypeName, one.front()).first;
            cxxRecordsToIndex_.push_back(&stored->first);
        }
        registeringCxxProjection_ = oldRegistering;
        registeringCxxProjectionMembers_ = oldMembers;
        projectingCxxRecords_.erase(stableTypeName);
        pendingCxxRecordProjections_.erase(stableTypeName);
        if (includeMembers) return true;
        pendingCxxMemberProjections_[stableTypeName] = file;

        // Install lifetime members during the initial projection, before codegen can retain them.
        // The gate path requests only dtor/copy/move; other callers keep the full ctor projection.
        if (gateSpecialMembersOnly)
            EnsureCxxGateSpecialMembersProjected(stableTypeName);
        else
        {
            EnsureCxxMemberProjected(stableTypeName, "__dtor");
            EnsureCxxMemberProjected(stableTypeName, "__ctor");
        }
        const auto layout = dataStructures.find(stableTypeName);
        if (cxxNontrivialRecords_.count(stableTypeName) != 0 && layout != dataStructures.end()
            && layout->second.StructType != nullptr && !layout->second.StructType->isOpaque()
            && layout->second.StructType->isSized())
            GetOrCreateCxxClassDestructor(stableTypeName);
        return true;
}

/*
 * R1 demand-only special members. A live group's header harvest leaves the implicit / defaulted
 * special members and inline-vtable virtuals of its records undefined (the transitive
 * instantiation behind them is most of chunk 0's cost, for records the program never
 * constructs), so their member facts - linkage name, local definition, refusal - are not final.
 * The first projection of such a record asks its group for a completion chunk: a marker per
 * record (plus each still-pending base, one chunk for the lot) that defines exactly what the
 * header harvest would have defined for it and re-harvests the members. Only those facts are
 * folded into the retained record; its layout, member list and spellings stay the header's.
 */
void LLVMBackend::CompleteCxxRecordSpecialMembers(const std::string& typeName)
{
        auto root = cxxRecordEntries_.find(typeName);
        if (root == cxxRecordEntries_.end() || !root->second.specialMembersPending) return;
        auto settle = [&](const std::string& name) {
            if (auto it = cxxRecordEntries_.find(name); it != cxxRecordEntries_.end())
                it->second.specialMembersPending = false;
        };
        auto owner = cxxSpecialMemberOwner_.find(typeName);
        if (owner == cxxSpecialMemberOwner_.end() || owner->second >= cxxImportGroups_.size())
        {
            settle(typeName);
            return;
        }
        const size_t ownerGroup = owner->second;
        /*
         * One chunk for the record and every still-pending record of the same group that its
         * projection reaches next - its bases and by-value fields - so a hierarchy completes in
         * one parse rather than one per class.
         */
        std::vector<std::string> batch;
        std::set<std::string> queued;
        auto collect = [&](auto&& self, const std::string& name) -> void {
            auto it = cxxRecordEntries_.find(name);
            if (it == cxxRecordEntries_.end() || !it->second.specialMembersPending
                || !queued.insert(name).second)
                return;
            auto recordOwner = cxxSpecialMemberOwner_.find(name);
            if (recordOwner == cxxSpecialMemberOwner_.end() || recordOwner->second != ownerGroup)
                return;
            batch.push_back(name);
            const CRecordEntry& record = it->second;
            for (const auto& base : record.bases) self(self, base.name);
            for (const auto& field : record.fields)
            {
                std::string element = field.ctype;
                if (const size_t bracket = element.find('['); bracket != std::string::npos)
                    element.erase(bracket);
                const std::string key = ValueFieldRecordKey(element);
                if (key.empty()) continue;
                if (auto found = cxxPendingSpecialBySpelling_.find(key);
                    found != cxxPendingSpecialBySpelling_.end())
                    self(self, found->second);
            }
        };
        collect(collect, typeName);
        llvm::TimeTraceScope scope("CxxCompleteSpecialMembersRequest", typeName);
        CxxRequestGroup group = MakeCxxClassRequestGroup(ownerGroup, typeName);
        CxxRequestGroupScope groupScope(*this, &group);
        // The extractor finds each record by its CFlat identity; the marker is a placeholder.
        std::vector<CxxRequestItem> items;
        std::string batchLabel = "SPECIAL_MEMBERS";
        for (const std::string& name : batch)
        {
            CxxRequestItem item;
            item.cflatName = name;
            item.cxxSpelling = "int";
            item.needDefinitions = true;
            item.explicitInstantiation = false;
            items.push_back(std::move(item));
            batchLabel += "|" + cflat_cinterop::StripCxxImportCollisionKeys(name);
        }
        const std::string requestSource = BuildCxxRequestIncludes(group)
            + BuildCxxRequestMarkers(items, /*instantiateAll*/ false) + "// " + batchLabel + "\n";
        const std::string requestKey = CxxTypeRequestCacheKey(group, batchLabel, requestSource,
            BuildCxxRequestClangArgs(group), /*emitDefinitions*/ true);
        CFileSigCacheEntry completed;
        std::string error;
        if (!TryLoadCxxTypeRequestCache(group, requestKey, /*emitDefinitions*/ true, completed,
                                        error, /*allowDisk*/ true))
        {
            cflat_cinterop::ExtractResult raw;
            error.clear();
            const bool oldCompleting = completingCxxSpecialMembers_;
            completingCxxSpecialMembers_ = true;
            const bool ran = RunCxxTypeRequests(group, items, "// " + batchLabel + "\n",
                                                /*emitDefinitions*/ true, raw, error);
            completingCxxSpecialMembers_ = oldCompleting;
            if (!ran || raw.records.empty())
            {
                // Incomplete facts would bind silently wrong members; stop at the first use.
                LogErrorMessage("could not complete the special members of C++ record '{}' for its "
                                "first use: {}",
                                { typeName, !error.empty() ? error : raw.firstError });
                for (const std::string& name : batch) settle(name);
                return;
            }
            completed.longDoubleWidth = raw.longDoubleWidth;
            completed.longDoubleIsIEEEDouble = raw.longDoubleIsIEEEDouble;
            completed.targetTriple = raw.targetTriple;
            std::vector<CRecordEntry> mapped;
            MapRawRecords(raw, mapped);
            for (auto& record : mapped)
                if (const std::string key = CxxRegisteredRecordName(record); queued.count(key) != 0
                    && std::find(batch.begin(), batch.end(), key) != batch.end())
                    completed.records.push_back(std::move(record));
            completed.cxxBitcode = raw.bitcode;
            if (raw.demandRecorded)
            {
                completed.cxxDemandGroupKey = CxxIncrementalGroupKey(group);
                completed.cxxDemandReplayChunk = raw.demandReplayChunk;
            }
            StoreCxxTypeRequestCache(group, requestKey, /*emitDefinitions*/ true,
                                     CFileSigCacheEntry(completed), /*allowDisk*/ true, nullptr);
        }
        if (!completed.cxxBitcode.empty() && symbolSink_ == nullptr)
            AdoptCxxCompanionBitcode(completed.cxxBitcode);
        for (const std::string& name : batch)
        {
            auto retained = cxxRecordEntries_.find(name);
            if (retained == cxxRecordEntries_.end()) continue;
            const CRecordEntry* fresh = nullptr;
            for (const auto& candidate : completed.records)
                if (candidate.name == name) { fresh = &candidate; break; }
            CRecordEntry merged = retained->second;
            merged.specialMembersPending = false;
            if (fresh == nullptr)
                LogErrorMessage("could not complete the special members of C++ record '{}' for its "
                                "first use: the completion request returned no record", { name });
            if (fresh != nullptr)
                for (auto& member : merged.members.mut())
                {
                    auto match = std::find_if(fresh->members.begin(), fresh->members.end(),
                        [&](const auto& candidate) {
                            return candidate.kind == member.kind && candidate.name == member.name
                                && candidate.paramTypes == member.paramTypes
                                && candidate.isConst == member.isConst
                                && candidate.isVolatile == member.isVolatile
                                && candidate.refQualifier == member.refQualifier
                                && candidate.isTemplateSpecialization
                                    == member.isTemplateSpecialization
                                && candidate.isImplicit == member.isImplicit;
                        });
                    if (match == fresh->members.end()) continue;
                    member.linkageName = match->linkageName;
                    member.needsLocalDefinition = match->needsLocalDefinition;
                    member.definitionAssumed = match->definitionAssumed;
                    member.bindRefusal = match->bindRefusal;
                    member.refusalCause = match->refusalCause;
                    member.abi = match->abi;
                }
            StoreCxxRecordEntry(name, merged);
        }
}

void LLVMBackend::EnsureCxxGateSpecialMembersProjected(const std::string& typeName)
{
        EnsureCxxMemberProjected(typeName, "__dtor");
        EnsureCxxMemberProjected(typeName, "__copy_move_ctor");
}

LLVMBackend::CRecordLayoutDef LLVMBackend::CRecordLayoutDefOf(const CRecordEntry& r,
                                                             const std::string& file)
{
        return CRecordLayoutDef{ .file = file, .sizeBytes = r.sizeBytes,
            .alignBytes = r.alignBytes, .isUnion = r.isUnion, .isPacked = r.isPacked, .isCxx = r.isCxx,
            .fields = r.fields };
}

void LLVMBackend::RegisterCRecords(std::vector<CRecordEntry>& records, const std::string& fileForLsp)
{
        if (records.empty()) return;
        // Cold and warm (header cache) records both register here, so the check sees every import.
        for (const CRecordEntry& r : records)
            if (r.isCxx && !r.declHeader.empty()) CheckAnonymousRecordDeclHeader(r);
        // A C++ view of a tag is checked against the C definition an earlier import completed (and the
        // reverse), before the eager C++ path below can register it; a C++ view is never stored over a C one.
        for (const CRecordEntry& r : records)
        {
            if (r.name.empty() || r.isOpaqueForward || !r.isCxx) continue;
            auto prior = cRecordLayoutDefs_.find(r.name);
            if (prior == cRecordLayoutDefs_.end())
                cRecordLayoutDefs_.emplace(r.name, CRecordLayoutDefOf(r, r.file.empty() ? fileForLsp : r.file));
            else if (!prior->second.isCxx && !CRecordLayoutMatches(prior->second, r))
                LogError(std::format("C struct '{}' is defined differently in '{}' and '{}'; "
                    "one tag takes one layout", r.name, ShortenImportPathForDisplay(prior->second.file),
                    ShortenImportPathForDisplay(r.file.empty() ? fileForLsp : r.file)));
        }
        /*
         * A same-named import's key is this program's view only. The caller's vector is often a
         * header / request cache entry, so it gets the program-independent names back on return.
         */
        struct UnkeyedNames
        {
            size_t index;
            std::string name, qualifiedName;
            std::vector<std::string> bases, virtualBases;
        };
        std::vector<UnkeyedNames> unkeyed;
        struct RestoreUnkeyed
        {
            std::vector<CRecordEntry>& records;
            std::vector<UnkeyedNames>& unkeyed;
            ~RestoreUnkeyed()
            {
                for (UnkeyedNames& u : unkeyed)
                {
                    CRecordEntry& r = records[u.index];
                    r.name = std::move(u.name);
                    r.qualifiedName = std::move(u.qualifiedName);
                    for (size_t b = 0; b < r.bases.size(); ++b) r.bases[b].name = std::move(u.bases[b]);
                    for (size_t b = 0; b < r.virtualBases.size(); ++b)
                        r.virtualBases[b].name = std::move(u.virtualBases[b]);
                }
            }
        } restoreUnkeyed{ records, unkeyed };
        for (size_t i = 0; i < records.size(); ++i)
            if (CRecordEntry& r = records[i]; r.isCxx)
            {
                // A record clang spells without a generated [cpp] struct is keyed apart from one.
                const bool clangOnly = r.canonicalCtype.find("__cflat_user::") == std::string::npos;
                UnkeyedNames u{ i, {}, {}, {}, {} };
                bool keyed = false;
                // Base names must match the canonical record names (MSVC STL members live in bases).
                auto canonical = [&](std::string& name, bool collision, std::string& unkeyedName) {
                    unkeyedName = CanonicalGeneratedCxxIdentity(name);
                    if (collision) name = CanonicalGeneratedCxxIdentity(CxxImportCollisionIdentity(name));
                    else name = unkeyedName;
                    keyed = keyed || name != unkeyedName;
                };
                canonical(r.name, clangOnly, u.name);
                canonical(r.qualifiedName, clangOnly, u.qualifiedName);
                u.bases.resize(r.bases.size());
                u.virtualBases.resize(r.virtualBases.size());
                for (size_t b = 0; b < r.bases.size(); ++b) canonical(r.bases[b].name, true, u.bases[b]);
                for (size_t b = 0; b < r.virtualBases.size(); ++b)
                    canonical(r.virtualBases[b].name, true, u.virtualBases[b]);
                if (keyed) unkeyed.push_back(std::move(u));
            }

        if (!registeringCxxProjection_
            && std::any_of(records.begin(), records.end(), [](const CRecordEntry& r) { return r.isCxx; }))
        {
            // Pass 1 of the eager path: specialization identity spellings for the whole batch
            // first, so a later record's reverse spelling can never shadow one.
            for (const CRecordEntry& r : records)
                if (r.isCxx && !r.canonicalCtype.empty() && r.name.find('$') != std::string::npos)
                {
                    cxxForeignTypeSpellings_.emplace(SqueezeCxxSpelling(r.canonicalCtype), r.name);
                    if (const std::string bare = ValueFieldRecordKey(r.canonicalCtype); !bare.empty())
                        cxxForeignTypeSpellings_.emplace(bare, r.name);
                }
            std::vector<CRecordEntry> cRecords;
            cRecords.reserve(records.size());
            for (const CRecordEntry& r : records)
            {
                if (r.isCxx)
                {
                    auto prior = cxxRecordEntries_.find(r.name);
                    const bool replacesOpaqueForward = !r.isOpaqueForward
                        && prior != cxxRecordEntries_.end() && prior->second.isOpaqueForward;
                    // A still-pending shell stands for a record the eager path had already laid
                    // out; a later batch's copy only adds spellings, unless it completes a forward.
                    if (pendingCxxRecordProjections_.count(r.name) != 0 && !replacesOpaqueForward)
                    {
                        RememberCxxRecordSpellings(r);
                        continue;
                    }
                    if (replacesOpaqueForward)
                    {
                        pendingCxxRecordProjections_.erase(r.name);
                        cxxRecords_.insert(r.name);
                        cxxTriviallyRelocatableRecords_.erase(r.name);
                        cxxTriviallyCopyableRecords_.erase(r.name);
                        cxxNontrivialRecords_.erase(r.name);
                        if (r.isTriviallyRelocatable)
                            cxxTriviallyRelocatableRecords_.insert(r.name);
                        const bool stdValueRecord = r.name.starts_with("std.pair$")
                            || r.name.starts_with("std.optional$")
                            || r.name.starts_with("std.tuple$");
                        if (r.isTriviallyCopyable || (stdValueRecord && r.hasTrivialDtor))
                            cxxTriviallyCopyableRecords_.insert(r.name);
                        else if (!r.isUnion)
                            cxxNontrivialRecords_.insert(r.name);
                        if (r.specialMembersPending && activeCxxRequestGroup_ != nullptr)
                        {
                            cxxSpecialMemberOwner_[r.name] = activeCxxRequestGroup_->primary;
                            if (const std::string key = ValueFieldRecordKey(r.canonicalCtype);
                                !key.empty())
                                cxxPendingSpecialBySpelling_.emplace(key, r.name);
                        }
                        RememberCxxRecordSpellings(r);
                        if (activeCxxRequestGroup_ != nullptr)
                            NoteCxxTypeOwner(r.name, activeCxxRequestGroup_->primary,
                                             /*overwrite*/ true);
                        cRecords.push_back(r);
                        continue;
                    }
                    auto existing = dataStructures.find(r.name);
                    if (existing == dataStructures.end() || existing->second.StructType == nullptr
                        || existing->second.StructType->isOpaque())
                        RegisterCxxRecordShell(r, fileForLsp);
                }
                else cRecords.push_back(r);
            }
            if (cRecords.empty()) return;
            // A C record (a C++ class's synthetic anonymous member) can hold a C++ record by
            // value; the eager path laid that out first in the same batch, so project it now.
            // That C++ record's own synthetic members sit in this batch too: they register on
            // demand (RegisterPendingSyntheticCRecord), the rest after the projections.
            SyntheticCRecordBatch batch;
            batch.records = &cRecords;
            batch.registered.assign(cRecords.size(), false);
            batch.file = fileForLsp;
            for (size_t i = 0; i < cRecords.size(); ++i)
            {
                std::string spelling = cRecords[i].name;
                for (size_t pos = 0; (pos = spelling.find('.', pos)) != std::string::npos; pos += 2)
                    spelling.replace(pos, 1, "::");
                batch.index.emplace(SqueezeCxxSpelling(spelling), i);
                batch.index.emplace(cRecords[i].name, i);
            }
            SyntheticCRecordBatch* const oldBatch = syntheticCRecordBatch_;
            syntheticCRecordBatch_ = &batch;
            for (const CRecordEntry& r : cRecords)
                for (const auto& field : r.fields) ProjectCxxByValueFieldRecord(field.ctype);
            syntheticCRecordBatch_ = oldBatch;
            std::vector<CRecordEntry> remaining;
            for (size_t i = 0; i < cRecords.size(); ++i)
                if (!batch.registered[i]) remaining.push_back(std::move(cRecords[i]));
            if (remaining.empty()) return;
            const bool oldRegistering = registeringCxxProjection_;
            const bool oldMembers = registeringCxxProjectionMembers_;
            registeringCxxProjection_ = true;
            registeringCxxProjectionMembers_ = true;
            RegisterCRecords(remaining, fileForLsp);
            registeringCxxProjection_ = oldRegistering;
            registeringCxxProjectionMembers_ = oldMembers;
            return;
        }

        // Pass 1: opaque shells. CFlat-defined types win; anonymous records are skipped
        // (clang inlines their fields at the JSON layer).
        std::vector<CRecordEntry*> ours;
        ours.reserve(records.size());
        for (auto& r : records)
        {
            if (r.name.empty()) continue;
            if (!r.isCxx && r.isOpaqueForward)
                cOpaqueForwardRecordNames_.insert(r.name);
            // A definition is checked against the layout an earlier import completed for its tag:
            // C against C (a repeat is skipped), and a C or C++ view against the other (CFlat binds one name).
            const std::string defFile = r.file.empty() ? fileForLsp : r.file;
            if (!r.isOpaqueForward)
            {
                if (auto prior = cRecordLayoutDefs_.find(r.name); prior != cRecordLayoutDefs_.end())
                {
                    // C++ views are checked in the pre-pass above; a C record is compared with any prior.
                    if (!r.isCxx && !CRecordLayoutMatches(prior->second, r))
                        LogError(std::format("C struct '{}' is defined differently in '{}' and '{}'; "
                            "one tag takes one layout", r.name,
                            ShortenImportPathForDisplay(prior->second.file),
                            ShortenImportPathForDisplay(defFile)));
                    // A C++ view falls through to the existing C-vs-C++ binding rules, as before.
                    if (!r.isCxx && !prior->second.isCxx) continue;
                }
            }
            const auto prior = cxxRecordEntries_.find(r.name);
            const bool replacesOpaqueForward = r.isCxx && !r.isOpaqueForward
                && prior != cxxRecordEntries_.end() && prior->second.isOpaqueForward;
            // The namespace a C++ import declared a class in, so a dotted name under it may be
            // requested as a specialization later (see cxxForeignNamespaces_).
            if (r.isCxx)
            {
                NoteCxxForeignNamespace(r.name);
                // A record registered under a foreign IDENTITY (a class-template specialization)
                // is reachable from a field's C++ spelling only through this map.
                if (!r.canonicalCtype.empty() && r.name.find('$') != std::string::npos)
                {
                    cxxForeignTypeSpellings_.emplace(SqueezeCxxSpelling(r.canonicalCtype), r.name);
                    // The lookup strips an elaborated `class `/`struct ` keyword first, so key the
                    // stripped spelling too rather than assume which form clang produced.
                    if (const std::string bare = ValueFieldRecordKey(r.canonicalCtype); !bare.empty())
                        cxxForeignTypeSpellings_.emplace(bare, r.name);
                }
                if (activeCxxRequestGroup_ != nullptr)
                    NoteCxxTypeOwner(r.name, activeCxxRequestGroup_->primary,
                                     replacesOpaqueForward);
                for (size_t pos = 0; (pos = r.name.find('.', pos)) != std::string::npos; ++pos)
                    RegisterNamespace(r.name.substr(0, pos));
            }
            auto existing = dataStructures.find(r.name);
            if (existing != dataStructures.end())
            {
                // The forward pass may create an opaque shell for a requested C++ template
                // specialization, or a forward-only declaration completed by a later import.
                // A C definition completes only an opaque shell an earlier C import left open,
                // and only when no CFlat struct of that name exists (CFlat keeps its layout).
                const bool completesCOpaque = !r.isCxx && !r.isOpaqueForward
                    && cOpaqueForwardRecordNames_.count(r.name) != 0
                    && !IsCFlatStructName(r.name);
                if (existing->second.StructType == nullptr
                    || (r.isCxx && !existing->second.StructType->isOpaque() && !replacesOpaqueForward)
                    || (!r.isCxx && !(completesCOpaque && existing->second.StructType->isOpaque())))
                    continue;
                if (!r.isOpaqueForward) cRecordLayoutDefs_.emplace(r.name, CRecordLayoutDefOf(r, defFile));
                ours.push_back(&r);
                continue;
            }
            // A CFlat struct owns its tag: a tagged C definition with no forward creates no record.
            // A typedef name of an anonymous record is not a tag and keeps its C layout.
            if (!r.isCxx && !r.isOpaqueForward && !r.anonymousTypedef && !r.forwardDeclared
                && IsCFlatStructName(r.name))
            {
                cTagsShadowedByCFlat_.insert(r.name);
                continue;
            }
            // Create the opaque shell so later fields/records in the same batch can refer to it.
            CreateStructType(r.name, /*typeAndValues*/{});
            if (!r.isOpaqueForward) cRecordLayoutDefs_.emplace(r.name, CRecordLayoutDefOf(r, defFile));
            ours.push_back(&r);
        }

        // A C record embedding a shadowed tag by value (directly, in an array, or through another
        // such record) has no usable layout: refuse its uses by name.
        for (bool grew = true; grew; )
        {
            grew = false;
            for (CRecordEntry* rp : ours)
            {
                if (rp->isCxx || cRecordClashRefusals_.count(rp->name) != 0) continue;
                for (const auto& f : rp->fields)
                {
                    const std::string key = ValueFieldRecordKey(f.ctype);
                    std::string refusal;
                    if (cTagsShadowedByCFlat_.count(key) != 0)
                        refusal = std::format(
                            "cannot use '{}': it embeds '{}' by value, the C layout that the CFlat struct '{}' shadows",
                            rp->name, f.ctype, key);
                    else if (auto inner = cRecordClashRefusals_.find(key); inner != cRecordClashRefusals_.end())
                        refusal = std::format("cannot use '{}': it embeds '{}' by value; {}",
                                              rp->name, f.ctype, inner->second);
                    if (refusal.empty()) continue;
                    cRecordClashRefusals_.emplace(rp->name, std::move(refusal));
                    grew = true;
                    break;
                }
            }
        }

        /*
         * Pass 1b: lay a record out AFTER every record it holds BY VALUE. Pass 1 leaves an opaque
         * shell, and a field whose type is still a shell has no sized LLVM type - the layout below
         * would embed it as opaque bytes and its members would never resolve (a nested member class
         * is emitted after its owner by clang's traversal, so this is the common case). Pointer
         * fields create no edge, so a nested class pointing back at its owner cannot cycle; a cycle
         * that does exist keeps the original relative order.
         */
        {
            std::unordered_map<std::string, size_t> byKey;
            for (size_t i = 0; i < ours.size(); ++i)
            {
                const CRecordEntry& r = *ours[i];
                if (!r.name.empty()) byKey.emplace(SqueezeCxxSpelling(r.name), i);
                if (!r.canonicalCtype.empty())
                    if (const std::string key = ValueFieldRecordKey(r.canonicalCtype); !key.empty())
                        byKey.emplace(key, i);
                std::string cxxSpelling = r.name;
                for (size_t p = 0; (p = cxxSpelling.find('.', p)) != std::string::npos; p += 2)
                    cxxSpelling.replace(p, 1, "::");
                if (cxxSpelling != r.name) byKey.emplace(SqueezeCxxSpelling(cxxSpelling), i);
            }
            std::vector<CRecordEntry*> ordered;
            ordered.reserve(ours.size());
            std::vector<char> state(ours.size(), 0);      // 0 unvisited, 1 on stack, 2 emitted
            auto visit = [&](auto&& self, size_t i) -> void {
                if (state[i] != 0) return;
                state[i] = 1;
                for (const auto& f : ours[i]->fields)
                {
                    const std::string key = ValueFieldRecordKey(f.ctype);
                    if (key.empty()) continue;
                    auto it = byKey.find(key);
                    if (it == byKey.end() || it->second == i || state[it->second] != 0) continue;
                    self(self, it->second);
                }
                state[i] = 2;
                ordered.push_back(ours[i]);
            };
            for (size_t i = 0; i < ours.size(); ++i) visit(visit, i);
            ours.swap(ordered);
        }

        // Pass 2: bodies. On unmappable fields leave the opaque shell in place so a later
        // reference surfaces a clear error rather than crashing on a partial struct.
        // Member registration is DEFERRED to pass 3: a member's ABI recipe needs the layout of
        // every class it takes or returns by value, and that class may be laid out later in this
        // same batch (`padded_string::operator padded_string_view()` precedes the view's body).
        std::vector<std::pair<CRecordEntry*, bool>> deferredMembers;   // (record, laid out)
        for (CRecordEntry* rp : ours)
        {
            CRecordEntry& r = *rp;
            // M6 - a class whose layout cflat could NOT flatten (virtual inheritance, or a
            // bitfield / anonymous member inside a hierarchy) keeps the opaque shell from pass 1:
            // a pointer to it stays a legal handle, while every by-value or member use is refused
            // at the use site by RejectUnsupportedCxxLayout. A polymorphic class WITHOUT those
            // problems is laid out for real below - the vptr slot and each base subobject are
            // already in r.fields at clang's own offsets.
            if (r.isCxx && !r.layoutRefusal.empty())
            {
                cxxRecords_.insert(r.name);
                deferredMembers.emplace_back(&r, false);
                if (auto* s = GetSymbolSink())
                    s->Register(SymbolKind::Struct, r.name, fileForLsp, r.line,
                                r.col < 0 ? 0 : r.col, "class " + SpellType(*this,
                                    TypeAndValue{ .TypeName = r.name }));
                continue;
            }
            std::vector<DeclTypeAndValue> fields;
            bool anyOpaqueBlob = false;   // candidate for BindLazyCxxStdField
            std::set<std::string> tooDeepFields;
            bool ok = true;
            std::string badFieldName;
            std::string badFieldType;
            auto generatedIt = generatedCxxRecords_.find(r.name);
            const bool generated = r.isCxx && generatedIt != generatedCxxRecords_.end();
            if (generated)
            {
                fields = generatedIt->second.fields;
                auto* literal = generatedIt->second.literalType;
                const llvm::DataLayout& dl = module->getDataLayout();
                if (literal == nullptr || literal->isOpaque() || !literal->isSized())
                {
                    r.layoutRefusal = "generated CFlat field layout is not sized";
                    ok = false;
                }
                else
                {
                    const auto clangFields = r.fields;
                    auto marker = std::find_if(clangFields.begin(), clangFields.end(),
                        [](const CRecordFieldEntry& f) { return f.name == "__cflat_fields"; });
                    if (marker == clangFields.end())
                    {
                        r.layoutRefusal = "generated C++ struct has no __cflat_fields descriptor";
                        ok = false;
                    }
                    const uint64_t blockOffset = marker == clangFields.end()
                        ? 0 : marker->offsetBytes;
                    auto mapClangField = [&](const CRecordFieldEntry& f,
                                             std::vector<DeclTypeAndValue>& out) -> bool {
                        DeclTypeAndValue d;
                        TypeAndValue tv;
                        std::vector<uint64_t> arrDims;
                        std::string fieldSpelling = f.ctype;
                        if (f.isZeroSize)
                            if (size_t incomplete = fieldSpelling.find("[]"); incomplete != std::string::npos)
                                fieldSpelling.replace(incomplete, 2, "[0]");
                        std::string elemSpelling = StripFixedArrayDims(fieldSpelling, arrDims);
                        // Keep a typed element view for a flexible or zero-length member; its
                        // field address comes from the clang offset map, with no record storage.
                        if (f.isZeroSize && !arrDims.empty() && arrDims.front() == 0)
                            arrDims.front() = 1;
                        cTypeMapExceededPointerDepth_ = false;
                        if (!MapCTypeToTypeAndValue(elemSpelling, tv, r.isCxx))
                        {
                            if (r.isCxx && !f.isBitfield && arrDims.empty()
                                && MakeOpaqueFieldBlob(f, d))
                            {
                                if (cTypeMapExceededPointerDepth_) tooDeepFields.insert(f.name);
                                d.VariableName = f.name;
                                d.IsAnonymousMember = f.isAnonymousMember;
                                out.push_back(std::move(d));
                                return true;
                            }
                            r.layoutRefusal = std::format(
                                "generated C++ field '{}' has unsupported type '{}'", f.name, f.ctype);
                            return false;
                        }
                        const bool incompleteArray = f.ctype.find("[]") != std::string::npos;
                        const bool zeroLengthArray = f.ctype.find("[0]") != std::string::npos;
                        if (!arrDims.empty())
                        {
                            tv.ConstArraySize = (incompleteArray || zeroLengthArray) ? 1 : arrDims[0];
                            if (arrDims.size() > 1 || tv.Rare.engaged())
                                tv.Rare.mut().ConstInnerDimensions.assign(arrDims.begin() + 1, arrDims.end());
                        }
                        tv.IsFlexibleArrayMember = f.isZeroSize && !arrDims.empty();
                        tv.IsZeroLengthArrayMember = tv.IsFlexibleArrayMember && zeroLengthArray;
                        tv.IsCxxMutableField = f.isMutable;
                        MarkCxxReferenceField(f.ctype, tv, r.isCxx);
                        // C and C++ field pointers have a known one-level shape even though the
                        // shared type mapper leaves their ordinary value depth unrecorded.
                        if (tv.Pointer && !tv.ElemPointer
                            && !tv.IsFunctionPointer && !tv.IsCxxRef())
                            tv.PointerDepth = 1;
                        MarkCxxDeclaredConstField(tv, r.isCxx && f.isConst && !f.isMutable);
                        tv.CxxTopLevelConst = r.isCxx && f.isConst && !f.isMutable && tv.Pointer;
                        // A C++ `int* volatile f` field: the object-level volatile `&` must shift into level 1.
                        tv.CxxTopLevelVolatile = r.isCxx && f.isTopLevelVolatile;
                        if (r.isCxx && !arrDims.empty())
                            tv.CxxVolatileMask = CxxSpellingVolatileMask(f.ctype + "*");
                        static_cast<TypeAndValue&>(d) = tv;
                        d.VariableName = f.name;
                        d.IsAnonymousMember = f.isAnonymousMember;
                        if (f.isBitfield)
                        {
                            d.IsBitfield = true;
                            d.BitWidth = f.bitWidth;
                        }
                        out.push_back(std::move(d));
                        return true;
                    };

                    std::vector<CRecordFieldEntry> prefixRecords;
                    prefixRecords.reserve(clangFields.size());
                    // The C++ view of the CFlat bytes (anonymous union at the block offset) is not
                    // base storage: its members sit at the block and CFlat fields are laid out below.
                    for (const auto& f : clangFields)
                        if (f.name != "__cflat_fields"
                            && !((f.isAnonymousMember || f.isPromoted) && f.offsetBytes >= blockOffset))
                            prefixRecords.push_back(f);
                    std::vector<DeclTypeAndValue> prefixFields;
                    for (const auto& f : prefixRecords)
                        if (!mapClangField(f, prefixFields)) ok = false;
                    uint64_t prefixEnd = 0;
                    for (size_t i = 0; i < prefixRecords.size() && i < prefixFields.size(); ++i)
                    {
                        auto* type = GetType(prefixFields[i]);
                        if (type != nullptr && type->isSized())
                            prefixEnd = std::max<uint64_t>(prefixEnd,
                                prefixRecords[i].offsetBytes + dl.getTypeAllocSize(type));
                    }
                    CRecordEntry prefix = r;
                    prefix.fields = prefixRecords;
                    prefix.sizeBytes = 0;   // the CFlat fields follow: no tail padding here
                    InsertCxxLayoutPadding(prefix, prefixFields);

                    std::vector<DeclTypeAndValue> combined;
                    combined.reserve(prefixFields.size() + fields.size() + 1);
                    combined.insert(combined.end(), prefixFields.begin(), prefixFields.end());
                    std::vector<llvm::Type*> prefixTypes;
                    for (const auto& f : prefixFields)
                    {
                        auto* type = GetType(f);
                        if (type == nullptr || !type->isSized())
                        {
                            prefixTypes.clear();
                            break;
                        }
                        prefixTypes.push_back(type);
                    }
                    if (!prefixRecords.empty() && prefixTypes.empty()) ok = false;
                    if (prefixEnd > blockOffset)
                    {
                        r.layoutRefusal = std::format(
                            "generated C++ base storage ends at byte {}, past __cflat_fields at byte {}",
                            prefixEnd, blockOffset);
                        ok = false;
                    }
                    if (prefixEnd < blockOffset)
                    {
                        DeclTypeAndValue pad;
                        pad.TypeName = "u8";
                        pad.ConstArraySize = blockOffset - prefixEnd;
                        combined.push_back(std::move(pad));
                    }
                    combined.insert(combined.end(), fields.begin(), fields.end());
                    fields.swap(combined);

                    r.fields = prefixRecords;
                    const auto* layout = dl.getStructLayout(literal);
                    for (size_t fi = 0; fi < generatedIt->second.fields.size(); ++fi)
                    {
                        const auto& field = generatedIt->second.fields[fi];
                        if (field.IsPadding || field.VariableName.empty()) continue;
                        CRecordFieldEntry descriptor;
                        descriptor.name = field.VariableName;
                        descriptor.ctype = field.TypeName;
                        descriptor.access = cflat_cinterop::AccessPublic;
                        descriptor.isConst = field.IsConstObject();
                        descriptor.isMutable = field.IsCxxMutableField;
                        descriptor.offsetBytes = blockOffset + layout->getElementOffset((unsigned)fi);
                        auto* fieldType = GetType(field);
                        if (fieldType == nullptr || !fieldType->isSized())
                        {
                            r.layoutRefusal = std::format(
                                "generated field '{}' has no sized LLVM type", field.VariableName);
                            ok = false;
                            break;
                        }
                        descriptor.sizeBytes = dl.getTypeAllocSize(fieldType);
                        descriptor.alignBytes = dl.getABITypeAlign(fieldType).value();
                        r.fields.push_back(std::move(descriptor));
                    }
                }
            }
            else
            {
                fields.reserve(r.fields.size());
                for (const auto& f : r.fields)
                {
                    TypeAndValue tv;
                // Strip fixed-array dims before mapping: the shared mapper decays `[N]` to a
                // pointer (right for params, wrong for fields), so peel them here first.
                std::vector<uint64_t> arrDims;
                std::string fieldSpelling = f.ctype;
                // Outer brackets only: `default_delete<int[]>` is a class, not a flexible array.
                if (f.isZeroSize)
                    if (size_t incomplete = fieldSpelling.rfind("[]");
                        incomplete != std::string::npos && fieldSpelling.ends_with("]"))
                        fieldSpelling.replace(incomplete, 2, "[0]");
                std::string elemSpelling = StripFixedArrayDims(fieldSpelling, arrDims);
                // Keep a typed element view for a flexible or zero-length member; its field
                // address comes from the clang offset map, with no record storage.
                if (f.isZeroSize && !arrDims.empty() && arrDims.front() == 0)
                    arrDims.front() = 1;
                if (r.isCxx && f.ctype.find("::*") != std::string::npos)
                {
                    r.layoutRefusal = std::format(
                        "field '{}' of '{}' is a pointer to member; member-pointer fields are not supported (an ordinary pointer is not equivalent)",
                        f.name, r.name);
                    badFieldName = f.name;
                    badFieldType = f.ctype;
                    ok = false;
                    break;
                }
                cTypeMapExceededPointerDepth_ = false;
                if (!MapCTypeToTypeAndValue(elemSpelling, tv, r.isCxx))
                {
                    // A C++ field whose TYPE has no CFlat mapping yet (a class-template
                    // specialization such as `ImVector<T>`) still has a size and alignment
                    // from Clang: embed it as an opaque blob so the record and its other
                    // fields stay usable. Typed access to the blob goes through the request
                    // layer. A C field too deep to carry keeps the same bytes.
                    DeclTypeAndValue blob;
                    // A flexible array of such pointers has no storage of its own.
                    if (cTypeMapExceededPointerDepth_ && f.isZeroSize && f.sizeBytes == 0)
                    {
                        CRecordFieldEntry storage = f;
                        storage.sizeBytes = storage.alignBytes = 8;
                        if (MakeOpaqueFieldBlob(storage, blob))
                        {
                            blob.IsFlexibleArrayMember = true;
                            tooDeepFields.insert(f.name);
                            fields.push_back(std::move(blob));
                            continue;
                        }
                    }
                    if (!f.isBitfield && (r.isCxx ? arrDims.empty() : cTypeMapExceededPointerDepth_)
                        && MakeOpaqueFieldBlob(f, blob))
                    {
                        if (cTypeMapExceededPointerDepth_) tooDeepFields.insert(f.name);
                        if (verbose) std::cout << std::format("[verbose]   C++ struct '{}': field '{}' of type '{}' embedded as {} opaque bytes\n",
                            r.name, f.name, f.ctype, f.sizeBytes);
                        fields.push_back(std::move(blob));
                        anyOpaqueBlob = true;
                        continue;
                    }
                    badFieldName = f.name;
                    badFieldType = f.ctype;
                    if (verbose) std::cout << std::format("[verbose]   skipping C {} '{}': unsupported field '{}' of type '{}'\n",
                        r.isUnion ? "union" : "struct", r.name, f.name, f.ctype);
                    ok = false;
                    break;
                }
                tv.IsCxxMutableField = f.isMutable;
                MarkCxxReferenceField(f.ctype, tv, r.isCxx);
                MarkPointerFieldTarget(f.ctype, tv, r.isCxx);
                if (r.isCxx)
                    MarkCxxDeclaredConstField(tv, f.isConst && !f.isMutable);
                // A C field keeps its exact spelled pointee const (`const char* p`, a `PCSTR`, `int
                // *const *`; ctype is canonical), and its own top-level const (an array's is its element's).
                if (!r.isCxx && !tv.IsFunctionPointer && !tv.IsArrayView)
                {
                    const int depth = tv.ValuePointerDepth();
                    const uint32_t mask = CSpellingPointeeConstMask(elemSpelling, depth)
                        | (f.isConst && !f.isMutable
                            ? LLVMBackend::TypeAndValue::ConstBitAt(depth) : 0u);
                    if (mask != 0) tv.ConstMask = mask;
                }
                const bool incompleteArray = f.ctype.find("[]") != std::string::npos;
                const bool zeroLengthArray = f.ctype.find("[0]") != std::string::npos;
                if (!arrDims.empty())
                {
                    tv.ConstArraySize = (incompleteArray || zeroLengthArray) ? 1 : arrDims[0];
                    if (arrDims.size() > 1 || tv.Rare.engaged())
                        tv.Rare.mut().ConstInnerDimensions.assign(arrDims.begin() + 1, arrDims.end());
                }
                tv.IsFlexibleArrayMember = f.isZeroSize && !arrDims.empty();
                tv.IsZeroLengthArrayMember = tv.IsFlexibleArrayMember && zeroLengthArray;
                // A C fn-ptr field maps to a THIN function<T> ("__c_fn_ptr") - a bare,
                // pointer-sized C function pointer, same size as the void* it replaces, so the
                // struct layout is unchanged. Keeping the real signature makes MIDL COM vtable
                // slots (e.g. ID3D12DeviceVtbl) callable as `obj->lpVtbl->Method(obj, ...)`
                // through the existing thin-call path, instead of an opaque void* the user
                // must reinterpret by hand.

                // A pointer field to a KNOWN aggregate keeps its pointee type instead of decaying
                // to opaque void* (the shared mapper's default for struct pointers). This is what
                // makes a COM object's `lpVtbl` typed as `<Interface>Vtbl*` so the member-access
                // chain resolves; unknown/opaque pointees still fall back to void*.
                if (!tv.IsFunctionPointer && tv.Pointer && tv.TypeName == "void")
                {
                    int ptrLevels = 0;
                    std::string tag = AggregatePointeeTag(elemSpelling, ptrLevels);
                    // Clang spells a C++ class with no struct/union keyword, so
                    // AggregatePointeeTag cannot answer for one - CxxRecordPointeeTag can, and it
                    // covers the reference spelling (`Foo&`, which binds as a pointer) too.
                    if (tag.empty() && r.isCxx)
                        tag = CxxRecordPointeeTag(elemSpelling, ptrLevels);
                    if (!tag.empty() && ptrLevels <= 2 && dataStructures.find(tag) != dataStructures.end())
                        tv.TypeName = tag;   // keep Pointer / ElemPointer as the mapper set them
                }
                tv.CxxTopLevelVolatile = r.isCxx && f.isTopLevelVolatile;
                tv.CxxTopLevelConst = r.isCxx && f.isConst && !f.isMutable && tv.Pointer;
                if (r.isCxx && !arrDims.empty())
                    tv.CxxVolatileMask = CxxSpellingVolatileMask(f.ctype + "*");
                DeclTypeAndValue d;
                static_cast<TypeAndValue&>(d) = tv;
                d.VariableName = f.name;
                d.IsAnonymousMember = f.isAnonymousMember;
                if (f.isBitfield)
                {
                    d.IsBitfield = true;
                    d.BitWidth = f.bitWidth;
                }
                    fields.push_back(std::move(d));
                }
            }
            if (fields.empty() && r.isCxx && r.fields.empty())
            {
                // C++ empty classes still occupy sizeof(T) bytes (one byte for the usual
                // non-packed case). Keep a sized opaque shell so an empty foreign value can be
                // passed through a generated wrapper, while exposing no synthetic field to CFlat.
                CRecordFieldEntry storage;
                storage.sizeBytes = r.sizeBytes;
                storage.alignBytes = r.alignBytes;
                DeclTypeAndValue blob;
                if (!MakeOpaqueFieldBlob(storage, blob))
                {
                    cxxRecords_.insert(r.name);
                    deferredMembers.emplace_back(&r, false);
                    continue;
                }
                fields.push_back(std::move(blob));
            }
            if (!ok || fields.empty())
            {
                if (r.isCxx && r.layoutRefusal.empty())
                    r.layoutRefusal = IsLongDoubleSpelling(badFieldType)
                        && !IsCInteropLongDoubleSupported()
                    ? std::format("field '{}' of '{}': {}", badFieldName, r.name,
                                  CInteropLongDoubleRefusal())
                    : std::format(
                        "field '{}' of '{}' has unsupported C++ type '{}'",
                        badFieldName, r.name, badFieldType);
                if (r.isCxx && !r.layoutRefusal.empty())
                {
                    cxxRecords_.insert(r.name);
                    deferredMembers.emplace_back(&r, false);
                }
                continue;
            }
            // An opaque-shell by-value aggregate field has no size; CreateStructType would
            // assert "Cannot getTypeInfo() on unsized". Abandon and leave the shell.
            for (size_t fi = 0; fi < fields.size(); ++fi)
            {
                auto& d = fields[fi];
                if (d.Pointer) continue;            // pointers are always sized
                auto* ft = GetType(d);
                if (ft && !ft->isSized())
                {
                    // Same blob fallback: the field's record was itself refused or dropped,
                    // but Clang still told us how big the field is.
                    DeclTypeAndValue blob;
                    if (r.isCxx && fi < r.fields.size() && !r.fields[fi].isBitfield
                        && MakeOpaqueFieldBlob(r.fields[fi], blob))
                    {
                        if (verbose) std::cout << std::format("[verbose]   C++ struct '{}': field '{}' has no layout for type '{}' (its record was refused or never registered); embedded as {} opaque bytes\n",
                            r.name, d.VariableName, d.TypeName, r.fields[fi].sizeBytes);
                        d = std::move(blob);
                        anyOpaqueBlob = true;
                        continue;
                    }
                    if (verbose) std::cout << std::format("[verbose]   skipping C {} '{}': field '{}' has incomplete (unsized) type '{}'\n",
                        r.isUnion ? "union" : "struct", r.name, d.VariableName, d.TypeName);
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            // Imported records use the resolved target ABI; native CFlat structs retain the
            // existing MSVC-style packing. The pass produces synthetic slots and BitfieldInfo.
            std::vector<BitfieldInfo> packedBitfields;
            bool anyBitfields = false;
            for (const auto& tv : fields) { if (tv.IsBitfield) { anyBitfields = true; break; } }
            // A synthetic anonymous member of a C++ record is not itself isCxx, but carries
            // clang's size so a [[no_unique_address]] member inside it takes this layout too.
            bool clangZeroSizeLayout = (r.isCxx || r.sizeBytes != 0) && !generated
                && !r.isUnion && std::any_of(r.fields.begin(), r.fields.end(),
                    [](const CRecordFieldEntry& f) { return f.isZeroSize; });
            const bool hasZeroSizeFields = clangZeroSizeLayout && !anyBitfields;
            const bool hasPromotedFields = r.isCxx && !generated
                && std::any_of(r.fields.begin(), r.fields.end(),
                    [](const CRecordFieldEntry& f) { return f.isPromoted; });
            bool hasSemanticOnlyFields = hasZeroSizeFields || (hasPromotedFields && !r.isUnion);
            // With bitfields the zero-size members are lifted out before packing and appended
            // after the physical slots, so BitfieldInfo storage indices stay element indices.
            bool zeroSizeBitfields = clangZeroSizeLayout && anyBitfields;
            std::vector<DeclTypeAndValue> liftedZeroSizeFields;
            std::vector<uint64_t> liftedZeroSizeOffsets;
            if (zeroSizeBitfields)
            {
                std::vector<DeclTypeAndValue> kept;
                for (size_t i = 0; i < fields.size(); ++i)
                {
                    if (i < r.fields.size() && r.fields[i].isZeroSize)
                    {
                        liftedZeroSizeFields.push_back(fields[i]);
                        liftedZeroSizeOffsets.push_back(r.fields[i].offsetBytes);
                    }
                    else
                        kept.push_back(fields[i]);
                }
                fields.swap(kept);
            }
            std::vector<DeclTypeAndValue> cxxSemanticFields;
            std::vector<uint64_t> cxxFieldOffsets;
            std::vector<unsigned> cxxFieldElements;
            if (hasSemanticOnlyFields)
            {
                cxxSemanticFields = fields;
                CRecordEntry physical = r;
                physical.fields.clear();
                fields.clear();
                for (size_t i = 0; i < r.fields.size() && i < cxxSemanticFields.size(); ++i)
                {
                    cxxFieldOffsets.push_back(r.fields[i].offsetBytes);
                    if (r.fields[i].isZeroSize || r.fields[i].isPromoted)
                    {
                        cxxFieldElements.push_back(std::numeric_limits<unsigned>::max());
                        continue;
                    }
                    physical.fields.push_back(r.fields[i]);
                    fields.push_back(cxxSemanticFields[i]);
                }
                if (fields.empty() && r.sizeBytes != 0)
                {
                    DeclTypeAndValue storage;
                    storage.TypeName = "u8";
                    storage.ConstArraySize = r.sizeBytes;
                    fields.push_back(std::move(storage));
                }
                else
                    InsertCxxLayoutPadding(physical, fields);
                unsigned physicalIndex = 0;
                cxxFieldElements.clear();
                for (size_t semanticIndex = 0; semanticIndex < cxxSemanticFields.size(); ++semanticIndex)
                {
                    if (semanticIndex < r.fields.size()
                        && (r.fields[semanticIndex].isZeroSize || r.fields[semanticIndex].isPromoted))
                    {
                        cxxFieldElements.push_back(std::numeric_limits<unsigned>::max());
                        continue;
                    }
                    while (physicalIndex < fields.size() && fields[physicalIndex].VariableName.empty())
                        ++physicalIndex;
                    cxxFieldElements.push_back(physicalIndex++);
                }
            }
            // Save semantic fields before PackBitfields replaces them with __bfN slots;
            // used only for LSP symbol registration below.
            std::vector<DeclTypeAndValue> prePackFields;
            if (anyBitfields)
            {
                prePackFields = fields;
                fields = PackBitfields(fields, packedBitfields, !targetWindows_, r.isUnion,
                                       !r.isCxx && !targetWindows_, r.isPacked);
            }
            bool cBitfieldOffsetLayout = false;
            // C records and Itanium C++ records use Clang's byte-granular bitfield
            // offsets. Keep the Windows C++ path on its established MS-ABI packing.
            if (!r.isUnion && (!r.isCxx || (!targetWindows_ && !r.isPacked))
                && (anyBitfields || zeroSizeBitfields))
                cBitfieldOffsetLayout = InsertCBitfieldLayoutPadding(r, fields, packedBitfields);
            // Field offsets are clang's: pad wherever clang placed a field past natural packing
            // (over-aligned members, empty-member slots); a naturally laid-out C record gets none.
            if (!generated && !r.isUnion && !anyBitfields && !hasSemanticOnlyFields)
                InsertCxxLayoutPadding(r, fields);
            // A C record over-aligned past its members takes clang's alignment like an alignas C++
            // record: user alignment sizes it, physical alignment sets its ABI alignment.
            bool cOverAligned = false;
            if (!r.isCxx && !r.isPacked && !anyBitfields && r.alignBytes > 1)
            {
                uint64_t cMaxFieldAlign = 1;
                for (const auto& tv : fields)
                    if (llvm::Type* ft = GetType(tv); ft != nullptr && ft->isSized())
                        cMaxFieldAlign = std::max<uint64_t>(cMaxFieldAlign,
                            module->getDataLayout().getABITypeAlign(ft).value());
                cOverAligned = r.alignBytes > cMaxFieldAlign;
            }
            bool fellBackToBlob = false;
            if (r.fallbackToBlobOnLayoutMismatch && !r.isCxx && r.sizeBytes != 0)
            {
                std::vector<llvm::Type*> probeFields;
                probeFields.reserve(fields.size());
                for (const auto& field : fields)
                {
                    llvm::Type* type = GetType(field);
                    if (type == nullptr || !type->isSized())
                    {
                        probeFields.clear();
                        break;
                    }
                    probeFields.push_back(type);
                }

                llvm::StructType* probeType = nullptr;
                uint64_t probeUserAlign = 0;
                if (probeFields.size() == fields.size())
                {
                    if (r.isUnion)
                    {
                        const bool probeUnionClangAlign = r.isPacked || anyBitfields;
                        probeUserAlign = probeUnionClangAlign || cOverAligned ? r.alignBytes : 0;
                        uint64_t maxSize = 1;
                        llvm::Align maxAlign(1);
                        for (size_t i = 0; i < probeFields.size(); ++i)
                        {
                            llvm::Type* type = probeFields[i];
                            maxSize = std::max<uint64_t>(maxSize,
                                module->getDataLayout().getTypeAllocSize(type));
                            maxAlign = std::max(maxAlign,
                                module->getDataLayout().getABITypeAlign(type));
                            probeUserAlign = std::max<uint64_t>(probeUserAlign,
                                fields[i].UserAlignValue);
                        }
                        if (probeUserAlign > 1)
                            maxSize = llvm::alignTo(maxSize, probeUserAlign);
                        if (probeUnionClangAlign && probeUserAlign >= 1
                            && maxAlign.value() > probeUserAlign)
                            maxAlign = llvm::Align(probeUserAlign);
                        llvm::Type* alignType = maxAlign.value() == 8 ? builder->getInt64Ty()
                            : maxAlign.value() == 4 ? builder->getInt32Ty()
                            : maxAlign.value() == 2 ? builder->getInt16Ty() : builder->getInt8Ty();
                        const uint64_t elemSize = module->getDataLayout().getTypeAllocSize(alignType);
                        auto* bodyType = llvm::ArrayType::get(alignType,
                            (maxSize + elemSize - 1) / elemSize);
                        std::vector<llvm::Type*> unionFields{ bodyType };
                        probeType = llvm::StructType::get(*context, unionFields);
                    }
                    else
                    {
                        probeUserAlign = r.isPacked || clangZeroSizeLayout || cBitfieldOffsetLayout
                            || cOverAligned ? r.alignBytes : 0;
                        const uint64_t physicalAlignment =
                            (cBitfieldOffsetLayout && !r.isPacked) || cOverAligned ? r.alignBytes : 0;
                        if (probeUserAlign > 1)
                        {
                            auto* naturalType = llvm::StructType::get(*context, probeFields, r.isPacked);
                            const uint64_t natural = module->getDataLayout().getTypeAllocSize(naturalType);
                            const uint64_t padded = llvm::alignTo(natural, probeUserAlign);
                            if (padded > natural)
                                probeFields.push_back(llvm::ArrayType::get(builder->getInt8Ty(),
                                                                           padded - natural));
                        }
                        if (physicalAlignment > 1)
                        {
                            llvm::IntegerType* alignType = physicalAlignment >= 16 ? builder->getInt128Ty()
                                : physicalAlignment >= 8 ? builder->getInt64Ty()
                                : physicalAlignment >= 4 ? builder->getInt32Ty()
                                : physicalAlignment >= 2 ? builder->getInt16Ty()
                                : builder->getInt8Ty();
                            probeFields.push_back(llvm::ArrayType::get(alignType, 0));
                        }
                        probeType = llvm::StructType::get(*context, probeFields, r.isPacked);
                    }
                }

                auto layoutIt = dataStructures.find(r.name);
                if (probeType != nullptr && layoutIt != dataStructures.end())
                {
                    auto& data = layoutIt->second;
                    llvm::StructType* oldType = data.StructType;
                    auto oldFields = data.StructFields;
                    auto oldBitfields = data.Bitfields;
                    const uint64_t oldUserAlign = data.UserRequestedAlignment;
                    const bool oldOffsetLayout = data.CxxOffsetLayout;
                    data.StructType = probeType;
                    data.StructFields = fields;
                    data.Bitfields = packedBitfields;
                    if (probeUserAlign > 1) data.UserRequestedAlignment = probeUserAlign;
                    data.CxxOffsetLayout = false;
                    const std::string mismatch = VerifyImportedRecordLayout(r);
                    data.StructType = oldType;
                    data.StructFields = std::move(oldFields);
                    data.Bitfields = std::move(oldBitfields);
                    data.UserRequestedAlignment = oldUserAlign;
                    data.CxxOffsetLayout = oldOffsetLayout;
                    if (!mismatch.empty())
                    {
                        uint64_t blobAlign = r.alignBytes == 0 ? 1 : r.alignBytes;
                        if (blobAlign > 8) blobAlign = 8;
                        while (blobAlign > 1 && r.sizeBytes % blobAlign != 0) blobAlign /= 2;
                        const uint64_t blobCount = r.sizeBytes / blobAlign;
                        if (blobCount != 0)
                        {
                            DeclTypeAndValue blob;
                            blob.TypeName = blobAlign == 8 ? "u64" : blobAlign == 4 ? "u32"
                                : blobAlign == 2 ? "u16" : "u8";
                            blob.ConstArraySize = blobCount;
                            fields.assign(1, std::move(blob));
                            packedBitfields.clear();
                            prePackFields.clear();
                            liftedZeroSizeFields.clear();
                            liftedZeroSizeOffsets.clear();
                            anyBitfields = false;
                            cBitfieldOffsetLayout = false;
                            cOverAligned = false;
                            clangZeroSizeLayout = false;
                            zeroSizeBitfields = false;
                            hasSemanticOnlyFields = false;
                            fellBackToBlob = true;
                        }
                    }
                }
            }
            if (r.isUnion)
            {
                const bool cUnionClangAlign = !r.isCxx && (r.isPacked || anyBitfields);
                CreateUnionType(r.name, fields, r.isCxx || cUnionClangAlign || cOverAligned ? r.alignBytes : 0,
                                anyBitfields ? &packedBitfields : nullptr, cUnionClangAlign);
                if (hasPromotedFields)
                {
                    auto it = dataStructures.find(r.name);
                    if (it != dataStructures.end())
                    {
                        it->second.CxxOffsetLayout = true;
                        it->second.CxxFieldOffsets.reserve(r.fields.size());
                        it->second.CxxFieldElements.assign(r.fields.size(),
                            std::numeric_limits<unsigned>::max());
                        for (const auto& field : r.fields)
                            it->second.CxxFieldOffsets.push_back(field.offsetBytes);
                    }
                }
            }
            else
            {
                CreateStructType(r.name, fields,
                    r.isCxx || r.isPacked || clangZeroSizeLayout || cBitfieldOffsetLayout || cOverAligned
                        ? r.alignBytes : 0,
                    anyBitfields ? &packedBitfields : nullptr,
                    r.isPacked,
                    (cBitfieldOffsetLayout && !r.isPacked) || cOverAligned ? r.alignBytes : 0);
                if (zeroSizeBitfields)
                {
                    auto it = dataStructures.find(r.name);
                    if (it != dataStructures.end() && it->second.StructType != nullptr)
                    {
                        auto& data = it->second;
                        const llvm::StructLayout* sl =
                            module->getDataLayout().getStructLayout(data.StructType);
                        data.CxxFieldOffsets.clear();
                        data.CxxFieldElements.clear();
                        for (unsigned i = 0; i < data.StructFields.size(); ++i)
                        {
                            data.CxxFieldOffsets.push_back(sl->getElementOffset(i));
                            data.CxxFieldElements.push_back(i);
                        }
                        for (size_t i = 0; i < liftedZeroSizeFields.size(); ++i)
                        {
                            data.StructFields.push_back(liftedZeroSizeFields[i]);
                            data.CxxFieldOffsets.push_back(liftedZeroSizeOffsets[i]);
                            data.CxxFieldElements.push_back(std::numeric_limits<unsigned>::max());
                        }
                        data.CxxOffsetLayout = true;
                    }
                }
                if (hasSemanticOnlyFields)
                {
                    auto it = dataStructures.find(r.name);
                    if (it != dataStructures.end())
                    {
                        it->second.StructFields = cxxSemanticFields;
                        it->second.CxxOffsetLayout = true;
                        it->second.CxxFieldOffsets = std::move(cxxFieldOffsets);
                        it->second.CxxFieldElements = std::move(cxxFieldElements);
                    }
                }
                if (r.isCxx && anyOpaqueBlob)
                    if (auto it = dataStructures.find(r.name); it != dataStructures.end())
                        cxxOpaqueFieldOwners_[it->second.StructType] = r.name;
            }
            if (fellBackToBlob)
                if (auto it = dataStructures.find(r.name); it != dataStructures.end())
                {
                    it->second.Bitfields.clear();
                    it->second.CxxOffsetLayout = false;
                    it->second.CxxFieldOffsets.clear();
                    it->second.CxxFieldElements.clear();
                }
            if (!tooDeepFields.empty())
                if (auto it = dataStructures.find(r.name); it != dataStructures.end())
                    tooDeepOpaqueFields_[it->second.StructType] = tooDeepFields;
            if (!r.isCxx)
            {
                cRecords_.insert(r.name);
            }
            if (r.isCxx)
            {
                cxxRecords_.insert(r.name);
                RecordCxxFpRecordLeaves(r.name, r.fpLeaves);
                if (r.isTriviallyRelocatable) cxxTriviallyRelocatableRecords_.insert(r.name);
                const bool stdValueRecord = r.name.starts_with("std.pair$")
                                          || r.name.starts_with("std.optional$")
                                          || r.name.starts_with("std.tuple$");
                if (r.isTriviallyCopyable || (stdValueRecord && r.hasTrivialDtor))
                    cxxTriviallyCopyableRecords_.insert(r.name);
                // A class that is NOT trivially copyable owns its lifetime: every construction,
                // copy, move and destruction of it must route through the C++ special members
                // (M4b). A POLYMORPHIC class always lands here - its constructor is what writes
                // the vptr, so a CFlat bitwise store could never produce a valid object.
                else if (!r.isUnion)
                    cxxNontrivialRecords_.insert(r.name);
                // A layout cflat could not reproduce is a per-record refusal, not an import
                // failure: pointers to the record stay usable, every by-value or field use is
                // rejected at its own site with this reason (RejectUnsupportedCxxLayout).
                if (std::string mismatch = VerifyImportedRecordLayout(r); !mismatch.empty())
                {
                    r.layoutRefusal = std::move(mismatch);
                    if (generated)
                        LogErrorMessage("generated C++ struct '{}' has a layout disagreement: {}",
                                        { DisplayCxxClassName(r.name), r.layoutRefusal });
                    if (verbose) std::cout << std::format("[verbose]   C++ struct '{}': {}\n", r.name, r.layoutRefusal);
                }
                deferredMembers.emplace_back(&r, true);
            }
            else if (clangZeroSizeLayout)
            {
                // The enclosing C++ record's verifier refuses on this detail.
                if (std::string mismatch = VerifyImportedRecordLayout(r); !mismatch.empty())
                {
                    r.layoutRefusal = mismatch;
                    // Keep the detail only; the enclosing refusal supplies the prefix.
                    constexpr std::string_view prefix = "layout is not representable: ";
                    if (mismatch.starts_with(prefix)) mismatch.erase(0, prefix.size());
                    cxxAnonLayoutRefusals_[r.name] = std::move(mismatch);
                }
            }
            if (!r.isCxx && (anyBitfields || cOverAligned))
            {
                if (std::string mismatch = VerifyImportedRecordLayout(r); !mismatch.empty())
                    LogErrorMessage("C struct '{}' has a layout disagreement: {}",
                                    { r.name, mismatch });
            }
            if (auto* s = GetSymbolSink())
            {
                s->Register(SymbolKind::Struct, r.name, fileForLsp, r.line, r.col < 0 ? 0 : r.col,
                            (r.isUnion ? "union " : "struct ") + SpellType(*this,
                                TypeAndValue{ .TypeName = r.name }));
                // For bitfield records use prePackFields (semantic names before packing).
                if (zeroSizeBitfields)
                    prePackFields.insert(prePackFields.end(), liftedZeroSizeFields.begin(),
                                         liftedZeroSizeFields.end());
                const auto& symFields = hasSemanticOnlyFields ? cxxSemanticFields
                    : anyBitfields ? prePackFields : fields;
                for (const auto& f : symFields)
                {
                    if (f.VariableName.empty()) continue;  // skip unnamed padding markers
                    std::string annSig;
                    for (uint64_t d : f.Rare.get().ConstInnerDimensions)
                        annSig += "[" + std::to_string(d) + "] ";
                    if (f.ConstArraySize > 0)
                        annSig = "[" + std::to_string(f.ConstArraySize) + "] " + annSig;
                    std::string typeSig = SpellType(*this, f);
                    std::string fieldSig = annSig + typeSig + " " + f.VariableName;
                    if (f.IsBitfield && f.BitWidth > 0)
                        fieldSig += ":" + std::to_string(f.BitWidth);
                    s->Register(SymbolKind::Field, r.name + "." + f.VariableName,
                                fileForLsp, r.line, 0, fieldSig);
                }
            }
        }

        // Pass 3: members, now that every body in the batch exists.
        std::vector<const CRecordEntry*> inheritDeferred;
        if (registeringCxxProjectionMembers_)
        for (const auto& [rp, laidOut] : deferredMembers)
        {
            const CRecordEntry& r = *rp;
            RegisterCxxClassMembers(r, fileForLsp);
            if (!laidOut) continue;
            RegisterCxxInheritedMembers(r);
            inheritDeferred.push_back(rp);
            // Hook the C++ complete-object destructor into the SAME destructor slot CFlat uses for
            // its own owning struct locals, so every existing scope-exit, early-return, break and
            // continue cleanup path destroys it exactly once.
            if (cxxNontrivialRecords_.count(r.name) != 0)
                GetOrCreateCxxClassDestructor(r.name);
        }

        // Pass 3b: base-before-derived does NOT hold for a class template specialization used as
        // a base - clang emits cppt::TplBase<TplHolderA> AFTER cppt::TplHolderA, so the first
        // sweep saw no base to clone from. Repeat until nothing new is cloned; the clone step is
        // idempotent, so the only cost of an extra round is the scan. The cap bounds a pathological
        // hierarchy rather than a real one (each round resolves at least one more level).
        for (int round = 0; round < 8; ++round)
        {
            bool added = false;
            for (const CRecordEntry* rp : inheritDeferred)
                added |= RegisterCxxInheritedMembers(*rp);
            if (!added) break;
        }

        // Register each header-COM interface's IID as its "uuid" type annotation (over ALL records,
        // not just freshly-created `ours`, so a cache hit re-annotates already-registered types).
        // EmitIidGlobalFor then resolves iidof(<HeaderComType>) through the existing uuid path.
        for (const auto& r : records)
        {
            if (r.uuid.empty()) continue;
            std::vector<AnnotationValue> anns;
            if (auto it = typeAnnotations_.find(r.name); it != typeAnnotations_.end()) anns = it->second;
            bool had = false;
            for (auto& a : anns) if (a.Name == "uuid") { a.Value = r.uuid; had = true; }
            if (!had) anns.push_back(AnnotationValue{ "uuid", r.uuid });
            SetTypeAnnotations(r.name, std::move(anns));
        }

        RegisterCMacroAliases({}, {}, fileForLsp);

        if (verbose)
            std::cout << std::format("[verbose]   registered {} C record(s) from {}\n", ours.size(), fileForLsp);
    }

bool LLVMBackend::RejectUnsupportedCxxLayout(const std::string& typeName)
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || info->layoutRefusal.empty()) return false;
        LogError(std::format("C++ class '{}' {}", DisplayCxxClassName(typeName),
                             info->layoutRefusal));
        return true;
    }

bool LLVMBackend::RejectClashedCRecord(const std::string& typeName)
{
        auto refusal = cRecordClashRefusals_.find(ResolveTypeAlias(typeName));
        if (refusal == cRecordClashRefusals_.end()) return false;
        LogError(refusal->second);
        return true;
    }

bool LLVMBackend::RejectUnsizedCxxLayout(llvm::Type* type)
{
        while (auto* arrayTy = llvm::dyn_cast_or_null<llvm::ArrayType>(type))
            type = arrayTy->getElementType();
        auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(type);
        if (structTy == nullptr || structTy->isSized()) return false;
        // Error path only: find the class whose registered shell IS this type.
        for (const auto& [name, info] : cxxClasses_)
        {
            if (info.layoutRefusal.empty()) continue;
            auto data = dataStructures.find(name);
            if (data == dataStructures.end() || data->second.StructType != structTy) continue;
            // Inside a generic instantiation the class arrived as a type argument: report at
            // the user's instantiation site, not at the template line.
            const auto& origin = gts.activeInstantiationOrigin;
            std::optional<ReportingFileScope> atOrigin;
            if (origin.valid) atOrigin.emplace(this, origin.file, origin.line, origin.column);
            return RejectUnsupportedCxxLayout(name);
        }
        // A C record embedding a tag a CFlat struct shadows names that clash.
        for (const auto& [name, refusal] : cRecordClashRefusals_)
            if (auto data = dataStructures.find(name);
                data != dataStructures.end() && data->second.StructType == structTy)
                return RejectClashedCRecord(name);
        return false;
    }

bool LLVMBackend::IsNeverCompletedImportedRecord(llvm::Type* type) const
{
        auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(type);
        if (structTy == nullptr || structTy->isSized()) return false;
        for (const auto& [name, data] : dataStructures)
        {
            if (data.StructType != structTy) continue;
            if (cOpaqueForwardRecordNames_.count(name) != 0) return true;
            auto record = cxxRecordEntries_.find(name);
            if (record != cxxRecordEntries_.end() && record->second.isOpaqueForward) return true;
        }
        return false;
    }

// Only CFlat definitions are tracked in aggregateDefSites_, so a C opaque or never-completed C++
// shell never matches: its size never arrives.
bool LLVMBackend::IsDefinedLaterCFlatStruct(llvm::Type* type) const
{
        auto* structTy = llvm::dyn_cast_or_null<llvm::StructType>(type);
        if (structTy == nullptr || structTy->isSized()) return false;
        for (const auto& [name, data] : dataStructures)
        {
            if (data.StructType != structTy) continue;
            return aggregateDefSites_.count(name) != 0;
        }
        return false;
    }

void LLVMBackend::RecordDeferredPtrDiffElement(llvm::Type* elemType, const std::string& file,
        size_t line, size_t column)
{
        deferredPtrDiffElements_.push_back({ elemType, file, line, column, activeExpectScope_ });
    }

bool LLVMBackend::DeferredPtrDiffElementHasNoSize(const DeferredPtrDiffElement& entry) const
{
        return entry.ElemType == nullptr || !entry.ElemType->isSized()
            || module->getDataLayout().getTypeAllocSize(entry.ElemType) == 0;
    }

// Runs once every struct body is set. A zero-size element has no stride to divide by, exactly as
// at a defined-first site, so the same refusal is raised at the recorded site.
void LLVMBackend::ResolveDeferredPtrDiffElements()
{
        std::vector<DeferredPtrDiffElement> pending;
        pending.swap(deferredPtrDiffElements_);
        std::stable_sort(pending.begin(), pending.end(), [](const auto& a, const auto& b)
        {
            if (a.File != b.File) return a.File < b.File;
            if (a.Line != b.Line) return a.Line < b.Line;
            return a.Column < b.Column;
        });

        bool hadError = false;
        std::exception_ptr expectedMatch;
        const bool previousBatchMode = batchMode_;
        batchMode_ = true;
        try
        {
            for (size_t i = 0; i < pending.size(); )
            {
                size_t end = i + 1;
                while (end < pending.size() && pending[end].File == pending[i].File
                    && pending[end].Line == pending[i].Line && pending[end].Column == pending[i].Column)
                    ++end;

                bool hasNoSize = false;
                for (size_t j = i; j < end; ++j)
                    hasNoSize = hasNoSize || DeferredPtrDiffElementHasNoSize(pending[j]);
                if (hasNoSize)
                {
                    ReportingFileScope fileScope(this, pending[i].File, pending[i].Line, pending[i].Column);
                    try
                    {
                        LogError("pointer difference: the element type has no size, "
                                 "so there is no element count to divide by. Cast both "
                                 "pointers to a typed pointer first.");
                    }
                    // A file-scope expect_error match still ends the compile (master), after the drain.
                    catch (const ExpectedErrorReceived&)
                    {
                        if (!expectedMatch) expectedMatch = std::current_exception();
                    }
                    catch (const CompilerAbortException&)
                    {
                        hadError = true;
                    }
                }
                i = end;
            }
        }
        catch (...)
        {
            batchMode_ = previousBatchMode;
            throw;
        }
        batchMode_ = previousBatchMode;
        if (hadError)
            FailCompilation("pointer difference: the element type has no size");
        if (expectedMatch) std::rethrow_exception(expectedMatch);
    }

bool LLVMBackend::RejectAbstractCxxClass(const std::string& typeName, const char* what)
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || !info->isAbstract) return false;
        LogError(std::format(
            "cannot {} C++ class '{}': it is abstract (it has an unoverridden pure virtual "
            "member), so no complete object of it can exist - use a pointer to a derived class",
            what, DisplayCxxClassName(typeName)));
        return true;
    }

bool LLVMBackend::FindCxxBaseOffset(const std::string& derived, const std::string& base,
                                    uint64_t& offsetOut, bool& foundButInaccessible) const
{
        foundButInaccessible = false;
        if (derived == base) { offsetOut = 0; return true; }
        const CxxClassInfo* info = GetCxxClassInfo(derived);
        if (info == nullptr) return false;
        // `foundButInaccessible` means "reaches `base`, but not by a public non-virtual route":
        // a virtual base off the route says nothing, and a later public route clears it.
        for (const auto& b : info->bases)
        {
            const std::string resolvedIdentity = ResolveCxxBaseIdentity(b);
            // Record-only bases have no CxxClassInfo entry, so retain the direct spelling used
            // by the pre-identity lookup path instead of dropping the conversion.
            const std::string baseIdentity = resolvedIdentity.empty() ? b.name : resolvedIdentity;
            if (baseIdentity.empty()) continue;
            uint64_t inner = 0;
            bool innerInaccessible = false;
            const bool hit = baseIdentity == base
                || FindCxxBaseOffset(baseIdentity, base, inner, innerInaccessible);
            if (!hit) { foundButInaccessible = foundButInaccessible || innerInaccessible; continue; }
            if (b.isVirtual || b.access != cflat_cinterop::AccessPublic)
            {
                foundButInaccessible = true;
                continue;
            }
            foundButInaccessible = false;
            offsetOut = b.offsetBytes + (baseIdentity == base ? 0 : inner);
            return true;
        }
        return false;
    }

std::string LLVMBackend::CxxStructorReferentSpelling(const std::string& owner,
                                                     const std::string& linkage,
                                                     size_t paramIndex, size_t paramCount) const
{
        auto record = cxxRecordEntries_.find(owner);
        if (record == cxxRecordEntries_.end()) return {};
        std::string referent;
        for (const auto& member : Pin(record->second.members))
            if (member.linkageName == linkage && paramIndex < member.paramTypes.size()
                && member.paramTypes.size() == paramCount)
            {
                referent = member.paramTypes[paramIndex];
                break;
            }
        if (referent.starts_with("const ")) referent.erase(0, 6);
        while (!referent.empty() && (referent.back() == '&' || referent.back() == ' '))
            referent.pop_back();
        return referent;
}

bool LLVMBackend::FindCxxReferentSpellingOffset(const std::string& derived,
                                                const std::string& referent,
                                                uint64_t& offsetOut,
                                                const NamedVariable* source) const
{
        // Non-virtual edges only: their offsets hold in any object of the static type.
        auto nonVirtual = [&](auto& self, const std::string& name, uint64_t& out, int depth) -> bool {
            if (depth > 32) return false;
            if (std::string spelling; CxxSpellingForCflatType(name, spelling) && spelling == referent)
            { out = 0; return true; }
            const CxxClassInfo* info = GetCxxClassInfo(name);
            if (info == nullptr) return false;
            for (const auto& base : info->bases)
            {
                if (base.isVirtual) continue;
                if (base.canonicalType == referent) { out = base.offsetBytes; return true; }
                const std::string next = ResolveCxxBaseIdentity(base);
                uint64_t inner = 0;
                if (!next.empty() && self(self, next, inner, depth + 1))
                { out = base.offsetBytes + inner; return true; }
            }
            return false;
        };
        if (nonVirtual(nonVirtual, derived, offsetOut, 0)) return true;
        const CxxClassInfo* info = GetCxxClassInfo(derived);
        if (info == nullptr) return false;
        for (const auto& vb : info->virtualBases)
        {
            uint64_t inner = 0;
            const std::string identity = ResolveCxxBaseIdentity(vb);
            if (vb.canonicalType != referent
                && (identity.empty() || !nonVirtual(nonVirtual, identity, inner, 1)))
                continue;
            if (source != nullptr && !IsCxxCompleteObjectValue(*source))
            {
                std::string dottedReferent;
                for (size_t k = 0; k < referent.size(); ++k)
                    if (referent.compare(k, 2, "::") == 0) { dottedReferent += '.'; ++k; }
                    else dottedReferent += referent[k];
                cxxVirtualBaseRefusal_ = std::format(
                    "converting '{}' to its virtual base '{}' needs the object's dynamic type: only a "
                    "local, global or temporary '{}' converts, not a reference result, a dereferenced "
                    "pointer or an alias parameter (take the base from C++ instead)",
                    SpellType(*this, TypeAndValue{ .TypeName = derived }),
                    dottedReferent,
                    SpellType(*this, TypeAndValue{ .TypeName = derived }));
                return false;
            }
            offsetOut = vb.offsetBytes + inner;
            return true;
        }
        return false;
}

bool LLVMBackend::IsCxxCompleteObjectValue(const NamedVariable& value) const
{
        // A `final` class object is always the complete object: no more-derived type can hold it.
        if (const CxxClassInfo* info = GetCxxClassInfo(value.TypeAndValue.TypeName);
            info != nullptr && info->isFinal) return true;
        if (value.TypeAndValue.Pointer || value.TypeAndValue.IsAlias) return false;
        const llvm::Value* storage = value.Storage;
        if (storage == nullptr)
            return value.Primary != nullptr && value.Primary->getType()->isStructTy();
        if (IsAliasValue(storage)) return false;
        // Struct field steps keep a complete object (a member's type is exact); a byte step is a
        // base-subobject adjustment and proves nothing.
        for (;;)
        {
            storage = storage->stripPointerCasts();
            const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(storage);
            if (gep == nullptr) break;
            if (gep->getSourceElementType()->isIntegerTy(8)) return false;
            storage = gep->getPointerOperand();
        }
        return llvm::isa<llvm::AllocaInst>(storage) || llvm::isa<llvm::GlobalVariable>(storage);
}

bool LLVMBackend::LowerCxxValueBaseOffset(const std::string& derived, const std::string& base,
                                          uint64_t& offsetOut, const NamedVariable& source)
{
        bool inaccessible = false;
        cxxVirtualBaseRefusal_.clear();
        const bool found = FindCxxValueBaseOffset(derived, base, offsetOut, inaccessible, &source);
        if (!found && !cxxVirtualBaseRefusal_.empty()) LogError(cxxVirtualBaseRefusal_);
        cxxVirtualBaseRefusal_.clear();
        return found;
}

bool LLVMBackend::FindCxxValueBaseOffset(const std::string& derived, const std::string& base,
                                         uint64_t& offsetOut, bool& foundButInaccessible,
                                         const NamedVariable* source) const
{
        if (FindCxxBaseOffset(derived, base, offsetOut, foundButInaccessible)) return true;
        const CxxClassInfo* info = GetCxxClassInfo(derived);
        if (info == nullptr) return false;
        for (const auto& vb : info->virtualBases)
        {
            const std::string resolved = ResolveCxxBaseIdentity(vb);
            const std::string identity = resolved.empty() ? vb.name : resolved;
            if (identity.empty()) continue;
            uint64_t inner = 0;
            bool innerInaccessible = false;
            if (identity != base && !FindCxxBaseOffset(identity, base, inner, innerInaccessible))
                continue;
            if (vb.access != cflat_cinterop::AccessPublic) { foundButInaccessible = true; continue; }
            if (source != nullptr && !IsCxxCompleteObjectValue(*source))
            {
                cxxVirtualBaseRefusal_ = std::format(
                    "converting '{}' to its virtual base '{}' needs the object's dynamic type: only a "
                    "local, global or temporary '{}' converts, not a reference result, a dereferenced "
                    "pointer or an alias parameter (take the base from C++ instead)",
                    SpellType(*this, TypeAndValue{ .TypeName = derived }),
                    SpellType(*this, TypeAndValue{ .TypeName = base }),
                    SpellType(*this, TypeAndValue{ .TypeName = derived }));
                return false;
            }
            foundButInaccessible = false;
            offsetOut = vb.offsetBytes + (identity == base ? 0 : inner);
            return true;
        }
        return false;
}

llvm::Value* LLVMBackend::EmitCxxBaseAdjust(llvm::Value* ptr, uint64_t offsetBytes)
{
        if (ptr == nullptr || offsetBytes == 0) return ptr;
        auto* i8 = builder->getInt8Ty();
        llvm::Value* shifted = builder->CreateInBoundsGEP(i8, ptr, builder->getInt64(offsetBytes),
                                                         "cxx.base");
        // A global's address is never null: no select, so a global initializer stays constant.
        if (llvm::isa<llvm::Constant>(ptr) && llvm::isa<llvm::GlobalValue>(llvm::getUnderlyingObject(ptr)))
            return shifted;
        // The C++ derived-to-base conversion is null-preserving; clang emits the same select.
        llvm::Value* isNull = builder->CreateICmpEQ(
            ptr, llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptr->getType())),
            "cxx.base.isnull");
        return builder->CreateSelect(isNull, ptr, shifted, "cxx.base.adj");
    }

LLVMBackend::CxxBaseRoutes LLVMBackend::CollectCxxBaseRoutes(const std::string& derived,
                                                             const std::string& base,
                                                             bool bySpelling) const
{
        CxxBaseRoutes routes;
        auto walk = [&](auto& self, const std::string& name, bool underVirtual, bool isPublic,
                        uint64_t offset, int depth) -> void {
            const CxxClassInfo* info = depth > 32 ? nullptr : GetCxxClassInfo(name);
            if (info == nullptr) { routes.unknown = true; return; }
            for (const auto& b : info->bases)
            {
                const std::string resolved = ResolveCxxBaseIdentity(b);
                const std::string identity = resolved.empty() ? b.name : resolved;
                const bool isVirtual = underVirtual || b.isVirtual;
                const bool publicEdge = isPublic && b.access == cflat_cinterop::AccessPublic;
                const uint64_t at = offset + b.offsetBytes;
                const bool hit = bySpelling ? (!b.canonicalType.empty()
                                               && SqueezeCxxSpelling(b.canonicalType) == base)
                                            : (!identity.empty() && identity == base);
                if (hit)
                {
                    if (isVirtual) routes.viaVirtual = true;
                    else
                    {
                        ++routes.nonVirtual;
                        routes.offset = at;
                        routes.offsetPublic = publicEdge;
                    }
                    continue;
                }
                if (identity.empty()) { routes.unknown = true; continue; }
                self(self, identity, isVirtual, publicEdge, at, depth + 1);
            }
        };
        walk(walk, derived, false, true, 0, 0);
        return routes;
}

bool LLVMBackend::IsCxxAmbiguousBase(const std::string& derived, const std::string& base) const
{
        if (derived.empty() || base.empty() || derived == base || !IsCxxRecord(derived)
            || !IsCxxRecord(base))
            return false;
        return CollectCxxBaseRoutes(derived, base, false).nonVirtual > 1;
}

bool LLVMBackend::RejectCxxAmbiguousBaseConversion(const std::string& derived,
                                                   const std::string& base)
{
        if (!IsCxxAmbiguousBase(derived, base)) return false;
        LogError(std::format("ambiguous conversion from derived class '{}' to base class '{}'",
                             SpellType(*this, TypeAndValue{ .TypeName = derived }),
                             SpellType(*this, TypeAndValue{ .TypeName = base })));
        return true;
}

// `D[2][2]` (a row of a 3-D array too): SpellType spells no array dimensions.
static std::string SpellCxxMultiDimArray(LLVMBackend& backend, const LLVMBackend::TypeAndValue& src)
{
        const LLVMBackend::TypeAndValue array = LLVMBackend::RowAsFixedArray(src);
        std::string spelled = SpellType(backend, LLVMBackend::TypeAndValue{ .TypeName = array.TypeName })
            + std::format("[{}]", array.ConstArraySize);
        for (uint64_t inner : array.Rare.get().ConstInnerDimensions) spelled += std::format("[{}]", inner);
        return spelled;
}

bool LLVMBackend::IsCxxMultiDimArrayClassPointerConversion(const TypeAndValue& dest,
                                                            const TypeAndValue& src) const
{
        // Still an array after one decay step: a `D[2][2]` (or a `D[3][4]` row of a 3-D array)
        // decays to `D(*)[N]`, a pointer to a row, which converts to no other class pointer.
        const bool multiDim = !src.Pointer && !src.IsArrayView && !src.ElemPointer
            && ((src.ConstArraySize > 0 && !src.Rare.get().ConstInnerDimensions.empty())
                || src.Rare.get().ConstInnerDimensions.size() >= 2);
        return multiDim && dest.Pointer && dest.ValuePointerDepth() == 1 && !dest.ElemPointer
            && !dest.IsArrayView && !dest.IsFunctionPointer && dest.ConstArraySize == 0
            && !src.TypeName.empty() && src.TypeName != dest.TypeName
            && IsCxxRecord(src.TypeName) && IsCxxRecord(dest.TypeName);
}

bool LLVMBackend::IsMultiDimArrayElementPointerStore(const TypeAndValue& src,
                                                      const TypeAndValue& dest) const
{
        if (src.Pointer || src.IsArrayView || src.ElemPointer || src.ConstArraySize <= 0
            || src.Rare.get().ConstInnerDimensions.empty() || src.IsSimd || src.IsInterface
            || src.IsInterfacePointer || src.IsFunctionPointer)
            return false;
        if (!dest.Pointer || dest.ValuePointerDepth() != 1 || dest.ElemPointer || dest.IsArrayView
            || dest.IsFunctionPointer || dest.IsSimd || dest.ConstArraySize != 0
            || !dest.Rare.get().ConstInnerDimensions.empty() || ResolveTypeAlias(dest.TypeName) == "void")
            return false;
        return !IsCxxMultiDimArrayClassPointerConversion(dest, src);
}

bool LLVMBackend::RejectCxxMultiDimArrayClassPointerStore(const TypeAndValue& dest,
                                                          const TypeAndValue& src,
                                                          const std::string& destDesc)
{
        if (!IsCxxMultiDimArrayClassPointerConversion(dest, src)) return false;
        LogError(std::format(
            "cannot convert '{}' to '{}' for {}: a multi-dimensional array decays to a pointer to "
            "its first row, not to a class pointer", SpellCxxMultiDimArray(*this, src),
            SpellType(*this, dest), destDesc));
        return true;
}

bool LLVMBackend::RejectCxxClassPointerStore(const TypeAndValue& dest,
                                             const TypeAndValue& arraySrc,
                                             const std::string& destDesc)
{
        const TypeAndValue src = dest.ConstArraySize > 0 ? arraySrc : ArrayDecayedPointer(arraySrc);
        if (RejectCxxMultiDimArrayClassPointerStore(dest, src, destDesc)) return true;
        if (!dest.Pointer || !src.Pointer || dest.IsFunctionPointer || src.IsFunctionPointer
            || dest.IsArrayView || src.IsArrayView || dest.TypeName == src.TypeName
            || !IsCxxRecord(dest.TypeName) || !IsCxxRecord(src.TypeName))
            return false;
        const int depth = src.ValuePointerDepth();
        if (depth < 1 || dest.ValuePointerDepth() != depth) return false;
        const bool destDerives = CollectCxxBaseRoutes(dest.TypeName, src.TypeName, false).Found();
        const bool srcDerives = depth >= 2
            && CollectCxxBaseRoutes(src.TypeName, dest.TypeName, false).Found();
        if (!destDerives && !srcDerives) return false;
        const std::string srcClass = SpellType(*this, TypeAndValue{ .TypeName = src.TypeName });
        const std::string destClass = SpellType(*this, TypeAndValue{ .TypeName = dest.TypeName });
        if (depth == 1)
            LogError(std::format(
                "cannot convert '{}' to '{}' for {} implicitly: '{}' is derived from '{}', and a "
                "base-to-derived pointer conversion needs an explicit cast", SpellType(*this, src),
                SpellType(*this, dest), destDesc, destClass, srcClass));
        else
            LogError(std::format(
                "cannot convert '{}' to '{}' for {}: a multi-level pointer converts only to the "
                "same class, '{}' and '{}' differ", SpellType(*this, src), SpellType(*this, dest),
                destDesc, srcClass, destClass));
        return true;
}

llvm::Value* LLVMBackend::LowerCxxClassPointerCast(const TypeAndValue& arraySrc,
                                                   const TypeAndValue& dest, llvm::Value* ptr)
{
        // `(B*)derivedArray` is static_cast of the decayed `D*`, like the implicit store.
        const TypeAndValue src = ArrayDecayedPointer(arraySrc);
        if (ptr == nullptr || !ptr->getType()->isPointerTy() || !src.Pointer || !dest.Pointer
            || src.IsFunctionPointer || dest.IsFunctionPointer || src.IsArrayView
            || dest.IsArrayView || src.ValuePointerDepth() != 1 || dest.ValuePointerDepth() != 1
            || src.TypeName == dest.TypeName || !IsCxxRecord(src.TypeName)
            || !IsCxxRecord(dest.TypeName)
            || (builder->GetInsertBlock() == nullptr && !llvm::isa<llvm::Constant>(ptr)))
            return ptr;
        const std::string srcClass = SpellType(*this, TypeAndValue{ .TypeName = src.TypeName });
        const std::string destClass = SpellType(*this, TypeAndValue{ .TypeName = dest.TypeName });
        const std::string castDesc = std::format("cannot cast '{}' to '{}'", SpellType(*this, src),
                                                 SpellType(*this, dest));
        if (const CxxBaseRoutes up = CollectCxxBaseRoutes(src.TypeName, dest.TypeName, false);
            up.Found())
        {
            // A C-style cast to a base ignores access, as in C++; a virtual route asks clang.
            if (!up.NeedsClang()) return EmitCxxBaseAdjust(ptr, up.offset);
            if (up.nonVirtual > 1)
            {
                LogError(std::format("{}: '{}' is an ambiguous base of '{}'", castDesc, destClass,
                                     srcClass));
                return ptr;
            }
            return LowerCxxPointerToBase(src.TypeName, dest.TypeName, false, ptr,
                                         SpellType(*this, src), SpellType(*this, dest), "the cast");
        }
        const CxxBaseRoutes down = CollectCxxBaseRoutes(dest.TypeName, src.TypeName, false);
        if (!down.Found()) return ptr;
        if (down.nonVirtual > 1)
        {
            LogError(std::format("{}: '{}' is an ambiguous base of '{}'", castDesc, srcClass,
                                 destClass));
            return ptr;
        }
        if (down.viaVirtual)
        {
            LogError(std::format("{}: '{}' is a virtual base of '{}', so a static downcast cannot "
                                 "reach the derived object", castDesc, srcClass, destClass));
            return ptr;
        }
        if (down.offset == 0) return ptr;
        // static_cast to the derived class: step back over the base offset, null stays null.
        llvm::Value* shifted = builder->CreateInBoundsGEP(
            builder->getInt8Ty(), ptr, builder->getInt64(-static_cast<int64_t>(down.offset)),
            "cxx.derived");
        if (llvm::isa<llvm::Constant>(ptr) && llvm::isa<llvm::GlobalValue>(llvm::getUnderlyingObject(ptr)))
            return shifted;
        llvm::Value* isNull = builder->CreateICmpEQ(
            ptr, llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptr->getType())),
            "cxx.derived.isnull");
        return builder->CreateSelect(isNull, ptr, shifted, "cxx.derived.adj");
}

bool LLVMBackend::IsCxxDerivedToClangBasePointer(const TypeAndValue& from,
                                                 const TypeAndValue& to) const
{
        if (!from.Pointer || !to.Pointer || from.ElemPointer || to.ElemPointer
            || from.PointerDepth > 1 || to.PointerDepth > 1)
            return false;
        if (from.TypeName == to.TypeName || from.TypeName.empty() || to.TypeName.empty())
            return false;
        if (!IsCxxRecord(from.TypeName) || !IsCxxRecord(to.TypeName)) return false;
        const CxxClassInfo* info = GetCxxClassInfo(from.TypeName);
        if (info == nullptr || info->virtualBases.empty()) return false;
        return CollectCxxBaseRoutes(from.TypeName, to.TypeName, false).viaVirtual;
}

LLVMBackend::CxxSpelledParamRelation LLVMBackend::CxxVoidParamClassRelation(
    const FunctionSymbol& candidate, size_t index, const TypeAndValue& param,
    const TypeAndValue& arg, std::string& base, bool& bySpelling) const
{
        bySpelling = false;
        if (!candidate.IsCxx || (candidate.IsMethod && index == 0))
            return CxxSpelledParamRelation::None;
        if (!param.Pointer || param.TypeName != "void" || !arg.Pointer)
            return CxxSpelledParamRelation::None;
        return CxxSpelledClassPointerRelation(CxxReferenceParameterSpelling(candidate, index), param,
                                              arg, base, bySpelling);
}

LLVMBackend::CxxSpelledParamRelation LLVMBackend::CxxSpelledClassPointerRelation(
    const std::string& spelling, const TypeAndValue& param, const TypeAndValue& arg,
    std::string& base, bool& bySpelling) const
{
        using Rel = CxxSpelledParamRelation;
        bySpelling = false;
        if (!param.Pointer || param.TypeName != "void" || param.ElemPointer || param.IsAlias
            || param.IsRvalueRef || param.IsFunctionPointer || param.IsArrayView
            || param.IsCxxRefToPointer || param.IsCxxNullptrT || param.PointerDepth > 1)
            return Rel::None;
        if (!arg.Pointer || arg.ElemPointer || arg.IsFunctionPointer || arg.IsArrayView
            || arg.IsInterface || arg.PointerDepth > 1 || !IsCxxRecord(arg.TypeName))
            return Rel::None;
        if (spelling.empty() || spelling.find_first_of("&()[") != std::string::npos
            || std::count(spelling.begin(), spelling.end(), '*') != 1)
            return Rel::None;
        std::string referent = spelling.substr(0, spelling.find('*'));
        for (bool peeled = true; peeled; )
        {
            peeled = false;
            while (!referent.empty() && referent.back() == ' ') referent.pop_back();
            for (const char* w : { "const", "volatile" })
                if (referent.ends_with(w) && referent.size() > std::strlen(w)
                    && referent[referent.size() - std::strlen(w) - 1] == ' ')
                { referent.erase(referent.size() - std::strlen(w)); peeled = true; }
            for (const char* w : { "const ", "volatile ", "class ", "struct " })
                if (referent.starts_with(w)) { referent.erase(0, std::strlen(w)); peeled = true; }
        }
        if (referent.empty() || referent == "void") return Rel::None;
        TypeAndValue mappedType;
        bool mapped = false;
        if (TryMapCxxForeignSpelling(spelling, mappedType, mapped) && mapped && mappedType.Pointer
            && !mappedType.ElemPointer && IsCxxRecord(mappedType.TypeName))
        {
            if (mappedType.TypeName == arg.TypeName) return Rel::Same;
            const CxxBaseRoutes routes = CollectCxxBaseRoutes(arg.TypeName, mappedType.TypeName, false);
            if (routes.Found()) { base = mappedType.TypeName; return Rel::Base; }
            return routes.unknown ? Rel::None : Rel::Unrelated;
        }
        // The named class is not registered yet: compare clang's canonical spellings.
        const std::string squeezed = SqueezeCxxSpelling(referent);
        std::string argSpelling;
        if (auto record = cxxRecordEntries_.find(arg.TypeName);
            record != cxxRecordEntries_.end() && !record->second.canonicalCtype.empty())
            argSpelling = SqueezeCxxSpelling(StripCxxRecordTag(record->second.canonicalCtype));
        if (!argSpelling.empty() && argSpelling == squeezed) return Rel::Same;
        const CxxBaseRoutes routes = CollectCxxBaseRoutes(arg.TypeName, squeezed, true);
        if (routes.Found()) { base = referent; bySpelling = true; return Rel::Base; }
        return routes.unknown || argSpelling.empty() ? Rel::None : Rel::Unrelated;
}

bool LLVMBackend::CxxArgumentPointeeConst(const NamedVariable& argument) const
{
        const TypeAndValue& t = argument.TypeAndValue;
        if (!t.Pointer || t.IsFunctionPointer || t.IsInterface) return false;
        if (t.PointeeConst()) return true;
        if (argument.Primary == nullptr || !argument.Primary->getType()->isPointerTy()
            || llvm::isa<llvm::ConstantPointerNull>(argument.Primary))
            return false;
        const int depth = t.ValuePointerDepth();
        std::string slotName;
        if (depth >= 1 && ((StoredConstLevels(argument.Primary, slotName) >> (depth - 1)) & 1u) != 0)
            return true;
        // The provenance walk skips C++ record slots: read a native slot's own spelling (an
        // explicit cast stamps its own qualification on the load).
        auto* load = llvm::dyn_cast<llvm::LoadInst>(argument.Primary);
        if (load != nullptr && IsCxxRecord(t.TypeName) && load->getMetadata("cflat.const.cast") == nullptr)
            if (const TypeAndValue* slot = DeclaredConstSlot(load->getPointerOperand(), slotName))
                return slot->Pointer && !slot->IsArrayView && slot->ValuePointerDepth() == depth
                    && (slot->ConstMask & 1u) != 0;
        return false;
}

LLVMBackend::CxxPointeeConstRelation LLVMBackend::CxxCandidatePointeeConstRelation(
    const FunctionSymbol& candidate, size_t index, const NamedVariable& fromArgument,
    const TypeAndValue& to) const
{
        // C++ fixed arrays decay at this boundary; retain their element const for the shared
        // record/primitive pointer relation, including pointers to inner array dimensions.
        TypeAndValue decayedFrom = fromArgument.TypeAndValue;
        if (decayedFrom.TypeName.empty() && !fromArgument.InferSourceTypeName.empty())
            decayedFrom.TypeName = fromArgument.InferSourceTypeName;
        // A native pointer's pointee const lives on its value, not the loaded TypeAndValue.
        if (decayedFrom.Pointer && !decayedFrom.PointeeConst() && CxxArgumentPointeeConst(fromArgument))
            decayedFrom.ConstMask |= 1u;
        if (decayedFrom.ConstArraySize > 0 && !decayedFrom.Pointer
            && !decayedFrom.ElemPointer && !decayedFrom.IsArrayView
            && !decayedFrom.IsFunctionPointer && !decayedFrom.IsInterface)
        {
            decayedFrom.Pointer = true;
            if (decayedFrom.PointerDepth == 0) decayedFrom.PointerDepth = 1;
            decayedFrom.ConstArraySize = 0;
        }
        if (candidate.IsCxx && !(candidate.IsMethod && index == 0)
            && decayedFrom.Pointer && !decayedFrom.ElemPointer
            && !decayedFrom.IsFunctionPointer && !decayedFrom.IsArrayView
            && decayedFrom.ValuePointerDepth() == 1
            && to.Pointer && !to.ElemPointer && !to.IsAlias && !to.IsRvalueRef
            && !to.IsCxxRefToPointer && !to.IsFunctionPointer && !to.IsArrayView
            && to.ValuePointerDepth() == 1 && ResolveTypeAlias(to.TypeName) == "void")
        {
            bool targetConst = to.PointeeConst();
            const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
            if (!spelling.empty() && spelling.find_first_of("&()[") == std::string::npos)
                targetConst = CxxSpellingHasConstPointee(spelling);
            if (decayedFrom.PointeeConst() && !targetConst)
                return CxxPointeeConstRelation::Drops;
        }
        if (candidate.IsCxx && !(candidate.IsMethod && index == 0)
            && decayedFrom.Pointer && !decayedFrom.ElemPointer
            && !decayedFrom.Rare.get().ConstInnerDimensions.empty() && to.Pointer && to.ElemPointer)
        {
            const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
            std::string compactSpelling;
            for (char c : spelling)
                if (!std::isspace(static_cast<unsigned char>(c))) compactSpelling += c;
            // `int (*)[3]` and a qualified row pointer `int (*const)[3]`: qualifiers after the `*` are
            // the pointer's own, not the pointee's.
            bool rowPointer = false;
            for (size_t at = compactSpelling.find("(*"); at != std::string::npos && !rowPointer;
                 at = compactSpelling.find("(*", at + 1))
            {
                size_t pos = at + 2;
                for (bool skipped = true; skipped;)
                {
                    skipped = false;
                    for (const char* q : {"const", "volatile", "__restrict__", "__restrict", "restrict"})
                        if (compactSpelling.compare(pos, std::strlen(q), q) == 0)
                        {
                            pos += std::strlen(q);
                            skipped = true;
                            break;
                        }
                }
                rowPointer = compactSpelling.compare(pos, 2, ")[") == 0;
            }
            if (rowPointer)
            {
                const size_t open = spelling.find('(');
                const std::string pointeeSpelling = spelling.substr(0, open) + " *";
                return CxxPointeeConstRelationOf(decayedFrom, CxxSpellingHasConstPointee(pointeeSpelling));
            }
        }
        auto relation = CxxRecordPointeeConstRelation(decayedFrom, to);
        // Multi-level pointers need every pointee qualifier compared. Looking only at bit 0
        // makes `T* const*` indistinguishable from `T**` during overload selection.
        if (candidate.IsCxx && relation != CxxPointeeConstRelation::Unrelated
            && decayedFrom.Pointer && to.Pointer
            && !decayedFrom.IsFunctionPointer && !to.IsFunctionPointer
            && !IsCxxRecord(decayedFrom.TypeName) && !IsCxxRecord(to.TypeName)
            && decayedFrom.ValuePointerDepth() > 1
            && decayedFrom.ValuePointerDepth() == to.ValuePointerDepth()
            && !decayedFrom.TypeName.empty() && !to.TypeName.empty()
            && ResolveTypeAlias(decayedFrom.TypeName) == ResolveTypeAlias(to.TypeName))
        {
            const int depth = decayedFrom.ValuePointerDepth();
            const uint32_t sourceMask = decayedFrom.PointeeConstMask();
            uint32_t targetMask = to.PointeeConstMask();
            const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
            if (!spelling.empty() && spelling.find_first_of("()[]&") == std::string::npos)
                targetMask = CxxSpellingPointeeConstMask(spelling, depth);
            if ((sourceMask & ~targetMask) != 0)
                return CxxPointeeConstRelation::Drops;
            const uint32_t addedMask = targetMask & ~sourceMask;
            for (int level = 0; level < depth; ++level)
            {
                if ((addedMask & TypeAndValue::ConstBitAt(level)) == 0) continue;
                const uint32_t higherLevels = TypeAndValue::ConstBitsBelow(depth)
                    & ~TypeAndValue::ConstBitsThrough(level);
                if ((targetMask & higherLevels) != higherLevels)
                    return CxxPointeeConstRelation::Drops;
            }
            relation = addedMask == 0 ? CxxPointeeConstRelation::Same
                                      : CxxPointeeConstRelation::Adds;
        }
        if (!decayedFrom.Pointer || !to.Pointer) return relation;
        const std::string referenceSpelling = candidate.IsCxx
            ? CxxReferenceParameterSpelling(candidate, index) : std::string();
        CxxReferenceKind referenceKind = CxxReferenceKind::None;
        CxxSpellingWithoutRef(referenceSpelling, &referenceKind);
        if (candidate.IsCxx && referenceKind == CxxReferenceKind::RefToPointer
            && decayedFrom.Pointer && to.Pointer
            && decayedFrom.ElemPointer == to.ElemPointer
            && decayedFrom.ValuePointerDepth() == to.ValuePointerDepth()
            && !decayedFrom.TypeName.empty() && !to.TypeName.empty()
            && ResolveTypeAlias(decayedFrom.TypeName) == ResolveTypeAlias(to.TypeName))
        {
            return CxxPointeeConstRelationOf(
                decayedFrom, CxxSpellingHasConstPointee(referenceSpelling));
        }
        if (relation != CxxPointeeConstRelation::Unrelated || !candidate.IsCxx
            || (candidate.IsMethod && index == 0))
            return relation;
        if (!to.Pointer || to.TypeName != "void" || to.ElemPointer || to.IsAlias || to.IsRvalueRef
            || to.IsFunctionPointer || to.PointerDepth > 1 || !decayedFrom.Pointer
            || decayedFrom.ElemPointer || decayedFrom.IsFunctionPointer
            || decayedFrom.PointerDepth > 1 || !IsCxxRecord(decayedFrom.TypeName))
            return relation;
        std::string base;
        bool bySpelling = false;
        if (CxxVoidParamClassRelation(candidate, index, to, decayedFrom, base, bySpelling)
            == CxxSpelledParamRelation::Unrelated)
            return relation;
        // The pointee const is whatever the spelling puts before its single `*`.
        bool toConst = to.PointeeConst();
        const std::string spelling = CxxReferenceParameterSpelling(candidate, index);
        if (const size_t star = spelling.find('*');
            star != std::string::npos && spelling.find('*', star + 1) == std::string::npos
            && spelling.find_first_of("&()[") == std::string::npos)
        {
            const std::string referent = " " + spelling.substr(0, star) + " ";
            toConst = referent.find(" const ") != std::string::npos;
        }
        return CxxPointeeConstRelationOf(decayedFrom, toConst);
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::CxxPointerReferenceNeedsConversion(
        const NamedVariable& argument, const TypeAndValue& param) const
{
        TypeAndValue from = argument.TypeAndValue;
        if (!from.Pointer || !param.Pointer) return false;
        if (!from.PointeeConst() && CxxArgumentPointeeConst(argument))
            from.SetPointeeConstBit(true);
        if (from.ElemPointer != param.ElemPointer
            || from.ValuePointerDepth() != param.ValuePointerDepth())
            return false;
        if (from.PointeeConstMask() != param.PointeeConstMask())
            return true;
        // [dcl.init.ref]: a non-const lvalue reference to `volatile T*` cannot bind a `T*` lvalue.
        // The source's depth-1 volatile is read as CxxSourceVolatileMask reads it: a CFlat local keeps only the mask bit.
        const bool fromVolatile = (from.CxxVolatileMask & 1u) != 0 || from.IsCxxPointeeVolatile;
        const bool paramVolatile = (param.CxxVolatileMask & 1u) != 0 || param.IsCxxPointeeVolatile;
        if (param.ValuePointerDepth() == 1 && paramVolatile && !fromVolatile)
            return true;
        const auto relation = CxxRecordPointeeConstRelation(from, param);
        return relation == CxxPointeeConstRelation::Adds
            || relation == CxxPointeeConstRelation::Drops
            || IsCxxDerivedToBasePointer(from, param);
}

LLVM_ATTRIBUTE_NOINLINE bool LLVMBackend::CxxPointerReferenceBindingInvalid(
        const FunctionSymbol& candidate, size_t index, const NamedVariable& argument,
        const TypeAndValue& param, CxxPointeeConstRelation relation) const
{
        if (!argument.TypeAndValue.Pointer || candidate.UniqueName.starts_with("__cflat_tpl_")
            || (candidate.IsMethod && index == 0))
            return false;
        const CxxPointerReferenceInfo properties = CxxPointerReferenceProperties(
            candidate, index, param);
        if (!properties.IsReference || properties.IsConstReference || param.IsRvalueRef)
            return false;
        return relation == CxxPointeeConstRelation::Adds
            || CxxPointerReferenceNeedsConversion(argument, param)
            || IsCxxRvalueReferenceArgument(argument);
}

/*
 * A derived-to-virtual-base (or ambiguous) pointer conversion has no offset cflat may compute: the
 * virtual base sits where the most derived object put it, read at run time from the vtable (vbptr
 * on MS). Clang emits the conversion in `Base* w(Derived* p) { return p; }`, requested once per
 * class pair and only for such a conversion; an ill-formed one (ambiguous, inaccessible) is
 * refused with clang's diagnostic.
 */
llvm::Value* LLVMBackend::EmitCxxClangBaseConversion(const std::string& derived,
                                                     const std::string& baseSpelling,
                                                     llvm::Value* ptr, std::string& error)
{
        if (ptr == nullptr || !ptr->getType()->isPointerTy())
        {
            error = "the converted value is not a pointer";
            return nullptr;
        }
        std::string derivedSpelling;
        if (!CxxSpellingForCflatType(derived, derivedSpelling))
        {
            error = "the C++ class type is not registered";
            return nullptr;
        }
        const std::string key = derivedSpelling + "|" + baseSpelling;
        auto known = cxxBaseConversionWrappers_.find(key);
        if (known == cxxBaseConversionWrappers_.end())
        {
            std::string wrapperName = std::format("__cflat_tobase_{:016x}",
                                                  HashWrapperKey(key + "|base-conversion"));
            std::string refusal;
            auto groupIt = cxxTypeOwnerGroup_.find(derived);
            CxxRequestGroup group = groupIt == cxxTypeOwnerGroup_.end()
                ? CxxRequestGroup{} : MakeCxxClassRequestGroup(groupIt->second, derived);
            if (group.headers.empty())
                refusal = "the C++ class's import group is unavailable";
            else
            {
                const std::string source = "extern \"C\" __attribute__((weak)) " + baseSpelling
                    + " * " + wrapperName + "(" + derivedSpelling + " * p0) noexcept { return p0; }\n";
                CxxRequestGroupScope groupScope(*this, &group);
                CSigEntry bound;
                std::string wrapperError;
                if (RequestGeneratedCxxWrapper(group, source, wrapperName, "BASE_CONVERSION", bound,
                                               wrapperError))
                {
                    bound.name = wrapperName;
                    RegisterCSignatures({ bound }, group.headers.front());
                }
                else
                {
                    std::string cause = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
                    if (cause.empty()) cause = FirstCxxErrorLine(wrapperError);
                    if (cause.empty()) cause = "the generated C++ conversion could not be compiled";
                    refusal = cause.starts_with("clang: ") ? cause : "clang: " + cause;
                }
            }
            if (!refusal.empty()) wrapperName.clear();
            known = cxxBaseConversionWrappers_.emplace(key, std::make_pair(wrapperName, refusal)).first;
        }
        if (known->second.first.empty())
        {
            error = known->second.second;
            return nullptr;
        }
        llvm::Function* fn = nullptr;
        if (auto it = functionTable.find(known->second.first); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.UniqueName == known->second.first && symbol.Function != nullptr)
                    fn = llvm::dyn_cast<llvm::Function>(symbol.Function);
        if (fn == nullptr) fn = module->getFunction(known->second.first);
        if (fn == nullptr || fn->arg_size() != 1 || !fn->getReturnType()->isPointerTy())
        {
            error = "the generated C++ base conversion could not be registered";
            return nullptr;
        }
        ValidateCxxDemandAtUseSite(known->second.first);
        return builder->CreateCall(fn->getFunctionType(), fn, { ptr }, "cxx.base.clang");
}

llvm::Value* LLVMBackend::LowerCxxPointerToBase(const std::string& derived, const std::string& base,
                                                bool bySpelling, llvm::Value* ptr,
                                                const std::string& srcDesc,
                                                const std::string& destDesc,
                                                const std::string& what, bool* refused)
{
        if (refused != nullptr) *refused = false;
        if (ptr == nullptr || !ptr->getType()->isPointerTy()) return ptr;
        const CxxBaseRoutes routes = CollectCxxBaseRoutes(
            derived, bySpelling ? SqueezeCxxSpelling(base) : base, bySpelling);
        if (!routes.Found()) return ptr;
        if (!routes.NeedsClang())
        {
            if (bySpelling && routes.offsetPublic) return EmitCxxBaseAdjust(ptr, routes.offset);
            uint64_t off = 0;
            bool inaccessible = false;
            if (!bySpelling && FindCxxBaseOffset(derived, base, off, inaccessible))
                return EmitCxxBaseAdjust(ptr, off);
        }
        std::string baseSpelling = base;
        std::string error;
        llvm::Value* converted = nullptr;
        if (bySpelling || CxxSpellingForCflatType(base, baseSpelling))
            converted = EmitCxxClangBaseConversion(derived, baseSpelling, ptr, error);
        else
            error = "the C++ base class type is not registered";
        if (converted != nullptr) return converted;
        if (refused != nullptr) *refused = true;
        LogError(std::format("cannot convert '{}' to '{}' for {}: {}", srcDesc, destDesc, what,
                             error));
        return ptr;
}

bool LLVMBackend::LowerCxxReferenceToBase(const std::string& derived, const std::string& base,
                                          const NamedVariable& source, llvm::Value*& address)
{
        const CxxBaseRoutes routes = CollectCxxBaseRoutes(derived, base, false);
        // A complete object knows where its single virtual base sits; any other virtual or
        // ambiguous route asks clang.
        if (address != nullptr && address->getType()->isPointerTy() && routes.NeedsClang()
            && (routes.nonVirtual > 0 || !IsCxxCompleteObjectValue(source)))
        {
            TypeAndValue from{ .TypeName = derived };
            TypeAndValue to{ .TypeName = base };
            bool refused = false;
            address = LowerCxxPointerToBase(derived, base, false, address, SpellType(*this, from),
                                            SpellType(*this, to), "the reference", &refused);
            return !refused;
        }
        uint64_t offset = 0;
        if (!LowerCxxValueBaseOffset(derived, base, offset, source)) return false;
        address = EmitCxxBaseAdjust(address, offset);
        return true;
}

llvm::Value* LLVMBackend::AdjustCxxPointerForStore(const TypeAndValue& dest,
                                                   const TypeAndValue& arraySrc, llvm::Value* value,
                                                   const std::string& destDesc)
{
        // A fixed array source is its decayed pointer: `B* = D[2]` adjusts, `B** = D*[2]` is refused.
        const TypeAndValue src = dest.ConstArraySize > 0 ? arraySrc : ArrayDecayedPointer(arraySrc);
        if (value == nullptr || !value->getType()->isPointerTy()) return value;
        if (RejectCxxMultiDimArrayClassPointerStore(dest, src, destDesc)) return value;
        if (!dest.Pointer || !src.Pointer || dest.TypeName == src.TypeName) return value;
        if (!IsCxxRecord(dest.TypeName) || !IsCxxRecord(src.TypeName)) return value;
        if (RejectCxxClassPointerStore(dest, src, destDesc)) return value;
        // A virtual-base or ambiguous route is clang's conversion, never a static offset.
        if (!src.ElemPointer && !dest.ElemPointer
            && CollectCxxBaseRoutes(src.TypeName, dest.TypeName, false).NeedsClang())
            return LowerCxxPointerToBase(src.TypeName, dest.TypeName, false, value,
                                         SpellType(*this, src), SpellType(*this, dest), destDesc);
        uint64_t off = 0;
        bool inaccessible = false;
        if (FindCxxBaseOffset(src.TypeName, dest.TypeName, off, inaccessible))
            return EmitCxxBaseAdjust(value, off);
        if (inaccessible)
        {
            // Every user-facing surface demangles: `Box$int` is the internal spelling.
            const std::string srcBase = SpellType(*this, TypeAndValue{ .TypeName = src.TypeName });
            const std::string destBase = SpellType(*this, TypeAndValue{ .TypeName = dest.TypeName });
            LogError(std::format(
                "cannot convert '{}' to '{}' for {}: '{}' is not a PUBLIC base of '{}', and a "
                "conversion to a private or protected base is not allowed",
                SpellType(*this, src), SpellType(*this, dest), destDesc, destBase, srcBase));
        }
        return value;
    }

void LLVMBackend::RejectCxxClassPointerCompare(const TypeAndValue& arrayLhs,
                                               const TypeAndValue& arrayRhs)
{
        const TypeAndValue lhs = ArrayDecayedPointer(arrayLhs);
        const TypeAndValue rhs = ArrayDecayedPointer(arrayRhs);
        // `D[2][2] == B*` compares a row pointer with a class pointer: clang refuses it.
        for (const auto& [array, pointer] : { std::pair{ &lhs, &rhs }, std::pair{ &rhs, &lhs } })
            if (IsCxxMultiDimArrayClassPointerConversion(*pointer, *array))
            {
                LogError(std::format(
                    "cannot compare '{}' with '{}': a multi-dimensional array decays to a pointer "
                    "to its first row, not to a class pointer",
                    SpellCxxMultiDimArray(*this, array == &lhs ? lhs : rhs),
                    SpellType(*this, *pointer)));
                return;
            }
        auto shaped = [](const TypeAndValue& t) {
            return t.Pointer && !t.IsFunctionPointer && !t.IsArrayView && !t.IsInterfacePointer;
        };
        if (!shaped(lhs) || !shaped(rhs) || lhs.TypeName == rhs.TypeName
            || !IsCxxRecord(lhs.TypeName) || !IsCxxRecord(rhs.TypeName))
            return;
        const int depth = lhs.ValuePointerDepth();
        if (depth < 2 || rhs.ValuePointerDepth() != depth) return;
        // Unrelated classes are RejectImplicitPointeePointerStore's; only a base route is left.
        if (!CollectCxxBaseRoutes(lhs.TypeName, rhs.TypeName, false).Found()
            && !CollectCxxBaseRoutes(rhs.TypeName, lhs.TypeName, false).Found())
            return;
        LogError(std::format(
            "cannot compare '{}' with '{}': a multi-level pointer compares only with the same "
            "class, '{}' and '{}' differ", SpellType(*this, lhs), SpellType(*this, rhs),
            SpellType(*this, TypeAndValue{ .TypeName = lhs.TypeName }),
            SpellType(*this, TypeAndValue{ .TypeName = rhs.TypeName })));
}

void LLVMBackend::AdjustCxxClassPointerCompare(const TypeAndValue& arrayLhs,
                                               llvm::Value*& lhsValue,
                                               const TypeAndValue& arrayRhs,
                                               llvm::Value*& rhsValue)
{
        const TypeAndValue lhs = ArrayDecayedPointer(arrayLhs);
        const TypeAndValue rhs = ArrayDecayedPointer(arrayRhs);
        auto plain = [](const TypeAndValue& t) {
            return t.Pointer && !t.IsFunctionPointer && !t.IsArrayView && !t.IsInterfacePointer
                && t.ValuePointerDepth() == 1;
        };
        if (lhsValue == nullptr || rhsValue == nullptr || !plain(lhs) || !plain(rhs)
            || lhs.TypeName == rhs.TypeName || !IsCxxRecord(lhs.TypeName)
            || !IsCxxRecord(rhs.TypeName))
            return;
        if (CollectCxxBaseRoutes(lhs.TypeName, rhs.TypeName, false).Found())
            lhsValue = AdjustCxxPointerForStore(rhs, lhs, lhsValue, "comparison");
        else if (CollectCxxBaseRoutes(rhs.TypeName, lhs.TypeName, false).Found())
            rhsValue = AdjustCxxPointerForStore(lhs, rhs, rhsValue, "comparison");
}

llvm::Value* LLVMBackend::AdjustCxxPointerForUniqueAdoption(
    const NamedVariable& arg, const TypeAndValue& param, llvm::Value* value,
    const std::string& destDesc)
{
        if (value == nullptr || !value->getType()->isPointerTy()
            || !IsCoreUniqueType(param.TypeName))
            return value;
        const std::string targetName = MangledGenericArgument(*this, param.TypeName);
        const std::string sourceName = arg.TypeAndValue.TypeName;
        if (!IsCxxRecord(targetName) || !IsCxxRecord(sourceName)
            || targetName == sourceName)
            return value;
        if (RejectCxxAmbiguousBaseConversion(sourceName, targetName)) return value;

        uint64_t offset = 0;
        bool inaccessible = false;
        if (!FindCxxBaseOffset(sourceName, targetName, offset, inaccessible))
        {
            if (!inaccessible) return value;
            TypeAndValue destPointer;
            destPointer.TypeName = targetName;
            destPointer.Pointer = true;
            TypeAndValue sourcePointer = arg.TypeAndValue;
            sourcePointer.Pointer = true;
            return AdjustCxxPointerForStore(
                destPointer, sourcePointer, value, destDesc);
        }
        if (!CxxHasVirtualDestructor(targetName))
        {
            TypeAndValue targetType;
            targetType.TypeName = targetName;
            LogError(std::format(
                "cannot adopt a '{}' into 'unique {}*': '{}' has no virtual destructor, so "
                "deleting through the base would be undefined",
                SpellType(*this, arg.TypeAndValue), SpellType(*this, targetType),
                SpellType(*this, targetType)));
        }

        return EmitCxxBaseAdjust(value, offset);
    }

bool LLVMBackend::IsCxxUniquePtrPointee(const std::string& pointee) const
{
        if (pointee.empty() || !HasCxxImportGroup()) return false;
        const std::string resolved = ResolveTypeAlias(pointee);
        return IsCxxRecord(resolved) || IsCppStructName(resolved);
}

std::string LLVMBackend::CxxUniquePtrForUniqueKeyword(const std::string& pointee,
                                                      std::string& error)
{
        error.clear();
        if (!IsCxxUniquePtrPointee(pointee)) return {};
        const std::string resolved = ResolveTypeAlias(pointee);
        // Refused here, not at the clang instantiation: its unique_ptr failure surfaces at link time.
        if (ClassDeleteUnusable(resolved))
        {
            error = UnusableUniqueDeleteMessage(resolved);
            return {};
        }
        std::string name = MangleGenericInstance(*this, "std.unique_ptr", { resolved });
        if (dataStructures.count(name) != 0 && CxxUniquePtrPointee(name) == resolved) return name;
        if (TryRequestCxxType("std.unique_ptr", { resolved }, name, error))
            return ResolveTypeAlias(name);
        if (error.empty() || error.find("does not name a C++ class type") != std::string::npos)
            error = std::format("'unique' on C++ class '{}' names std::unique_ptr<{}>, which no "
                                "imported C++ header declares - add 'import cpp \"memory\";'",
                                SpellType(*this, TypeAndValue{ .TypeName = resolved }),
                                SpellType(*this, TypeAndValue{ .TypeName = resolved }));
        return {};
}

std::string LLVMBackend::CxxUniquePtrPointee(const std::string& typeName) const
{
        if (!typeName.starts_with("std.unique_ptr$")) return {};
        TypeSpelling spelling;
        if (!DemangleType(*this, typeName, spelling) || spelling.base != "std.unique_ptr"
            || spelling.args.size() != 1)
            return {};
        return MangleType(*this, spelling.args[0]);
}

bool LLVMBackend::IsRawPointerForCxxUniquePtr(const std::string& typeName,
                                              const NamedVariable& source) const
{
        const std::string pointee = CxxUniquePtrPointee(typeName);
        if (pointee.empty()) return false;
        if (source.Primary != nullptr && llvm::isa<llvm::ConstantPointerNull>(source.Primary))
            return true;
        const TypeAndValue& tv = source.TypeAndValue;
        if (!tv.Pointer || tv.ElemPointer || tv.IsInterface || tv.IsFunctionPointer
            || tv.IsArrayView || tv.PointerDepth > 1)
            return false;
        const std::string sourceType = ResolveTypeAlias(tv.TypeName);
        if (sourceType == pointee) return true;
        return IsCxxRecord(sourceType) && IsCxxRecord(pointee) && IsCxxBaseOf(pointee, sourceType);
}

bool LLVMBackend::IsOwnedCxxAdoptSource(const NamedVariable& arg) const
{
        bool rebound = false;
        if (arg.BorrowsOwningLocal && arg.RarePtrs.get().OwningLocalStorage != nullptr)
        {
            const auto* owner = FindVariableByStorage(arg.RarePtrs.get().OwningLocalStorage);
            rebound = arg.PointerRebound || (owner != nullptr && owner->PointerRebound);
        }
        bool isBorrowed = arg.IsBorrowed || arg.IsAliasBorrow || arg.TypeAndValue.IsAlias
            || arg.BorrowsOwnedElement || (arg.BorrowsOwningLocal && !rebound);
        if (isBorrowed) return false;
        return arg.IsOwning || arg.IsOwningString || arg.IsOwningStruct || arg.TypeAndValue.IsMove
            || arg.IsExplicitMove || lastCallReturnsOwned || lastOwningResult
            || IsOwnedNewTemp(arg.Primary) || IsOwningPtrTempValue(arg.Primary)
            || IsMovedOutPtrValue(arg.Primary) || rebound
            || (arg.FieldName.empty() && !arg.CallerName.empty() && IsVariableOwning(arg.CallerName));
}

bool LLVMBackend::TryAdoptRawPointerIntoCxxUniquePtr(const std::string& typeName,
                                                    llvm::Value* slot,
                                                    const NamedVariable& source,
                                                    const std::string& destDesc,
                                                    const TypeAndValue* targetTypeInfo)
{
        if (slot == nullptr || !IsRawPointerForCxxUniquePtr(typeName, source)) return false;
        llvm::Value* value = source.Primary != nullptr ? source.Primary : LoadArgStorage(source);
        if (value == nullptr || !value->getType()->isPointerTy()) return false;
        if (llvm::isa<llvm::ConstantPointerNull>(value))
        {
            const auto* ctor = FindCxxDefaultCtor(typeName);
            if (ctor == nullptr) return false;
            EmitCxxStructorCall(typeName, *ctor, slot, {});
            return true;
        }
        const std::string pointee = CxxUniquePtrPointee(typeName);
        if (!IsOwnedCxxAdoptSource(source))
        {
            // Same owned/borrowed split as core unique<T>'s `move T*` ctor: adopting a borrow
            // would free the pointee twice.
            const std::string borrowed = BorrowedSourceDiagnosticName(source);
            TypeAndValue fallbackType{ .TypeName = typeName };
            const std::string uniqueType = SpellDiagnosticType(*this,
                targetTypeInfo != nullptr ? *targetTypeInfo : fallbackType);
            if (destDesc == "the return value")
                LogErrorMessage(
                    "cannot return borrowed value '{}' as '{}'; the return type owns the pointee - "
                    "use 'new', a move source, or a move-returning call",
                    { borrowed.empty() ? std::string("expression") : borrowed, uniqueType });
            else if (borrowed.empty())
                LogErrorMessage(
                    "cannot adopt a borrowed value into '{}' for {} - the source still owns it; "
                    "use 'new', a 'move' expression, or a move-returning call",
                    { uniqueType, destDesc });
            else
                LogErrorMessage(
                    "cannot adopt borrowed value '{}' into '{}' for {} - the source still owns it; "
                    "use 'new', a 'move' expression, or a move-returning call",
                    { borrowed, uniqueType, destDesc });
            return true;
        }
        const std::string sourceType = ResolveTypeAlias(source.TypeAndValue.TypeName);
        if (sourceType != pointee && !CxxHasVirtualDestructor(pointee))
        {
            TypeAndValue targetType{ .TypeName = pointee };
            LogError(std::format(
                "cannot adopt a '{}' into 'unique {}*': '{}' has no virtual destructor, so "
                "deleting through the base would be undefined",
                SpellType(*this, source.TypeAndValue), SpellType(*this, targetType),
                SpellType(*this, targetType)));
            return true;
        }
        // A derived pointer is adjusted to its base subobject here, as C++ would at the
        // unique_ptr(pointer) parameter.
        if (sourceType != pointee)
        {
            if (RejectCxxAmbiguousBaseConversion(sourceType, pointee)) return true;
            uint64_t offset = 0;
            bool inaccessible = false;
            if (!FindCxxBaseOffset(sourceType, pointee, offset, inaccessible)) return false;
            value = EmitCxxBaseAdjust(value, offset);
        }
        // A named source is consumed like a core unique<T>'s `move T*` argument: its slot reads
        // null afterwards, so its own ownership flag can never free the adopted pointee too.
        llvm::Value* sourceSlot = source.Storage;
        if (sourceSlot == nullptr && !source.CallerName.empty())
            sourceSlot = FindVariableStorage(source.CallerName).Storage;
                    const std::string sourceName = !source.CallerName.empty() ? source.CallerName.get()
            : source.Storage != nullptr ? source.TypeAndValue.VariableName : std::string();
        if (sourceSlot != nullptr && sourceSlot->getType()->isPointerTy())
            builder->CreateStore(llvm::ConstantPointerNull::get(
                llvm::cast<llvm::PointerType>(value->getType())), sourceSlot);
        if (!sourceName.empty() && sourceSlot != nullptr)
        {
            RecordNullSet(sourceName);
            // An explicit `move p` of a raw pointer leaves p readable as null, not moved-from.
            if (source.IsExplicitMove)
            {
                MarkVariableUnmoved(sourceName);
                MarkVariableExplicitlyMovedNull(sourceName);
            }
        }
        TypeAndValue pointerType{ .TypeName = pointee };
        pointerType.Pointer = true;
        NamedVariable raw;
        raw.Primary = value;
        raw.BaseType = value->getType();
        raw.TypeAndValue = pointerType;
        raw.IsRvalue = true;
        const std::vector<NamedVariable> rawArgs{ raw };
        std::string why;
        const auto ctorTypes = std::vector<TypeAndValue>{ pointerType };
        TryBindRefusedCxxMember(typeName, "__ctor", ctorTypes.size());
        const auto* ctor = SelectCxxConstructor(typeName, ctorTypes, why, false, &rawArgs);
        if (ctor == nullptr)
        {
            TryBindRefusedCxxMember(typeName, "__ctor", ctorTypes.size());
            ctor = SelectCxxConstructor(typeName, ctorTypes, why, false, &rawArgs);
        }
        // The listed pick is the constructor called here (no clang-resolved wrapper).
        if (std::string refusal = CxxConstructorBodyRefusalError(ctor); !refusal.empty())
            LogError(refusal);
        if (ctor == nullptr)
        {
            LogError(std::format("cannot adopt a raw pointer into '{}' for {}: {}",
                                 SpellType(*this, TypeAndValue{ .TypeName = typeName }),
                                 destDesc, why));
            return true;
        }
        EmitCxxStructorCall(typeName, *ctor, slot, { value }, &rawArgs);
        // The unique_ptr now owns the pointee: no end-of-expression release of the source temp.
        ConsumeOwnedNewTemp(source.Primary);
        ConsumeOwnedNewTemp(value);
        lastOwningResult = false;
        lastCallReturnsOwned = false;
        return true;
}

llvm::Value* LLVMBackend::AdoptRawPointerAsCxxUniquePtrValue(const std::string& typeName,
                                                             const NamedVariable& source,
                                                             const std::string& destDesc)
{
        if (!IsRawPointerForCxxUniquePtr(typeName, source)) return nullptr;
        llvm::Type* objectType = GetType(TypeAndValue{ .TypeName = typeName });
        if (objectType == nullptr || !objectType->isSized()) return nullptr;
        auto* slot = AllocaAtEntry(objectType, nullptr, "cxx.adopt.value");
        if (!TryAdoptRawPointerIntoCxxUniquePtr(typeName, slot, source, destDesc)) return nullptr;
        // Relocated, not copied: a default-deleter unique_ptr is one pointer, and the slot is
        // never destroyed, so the caller's store is the object's only owner.
        return CreateLoad(objectType, slot);
}

llvm::Value* LLVMBackend::CxxReferenceResultAsPointer(const TypeAndValue& dest,
                                                      const NamedVariable& src,
                                                      const std::string& destDesc)
{
        if (!dest.Pointer || dest.IsFunctionPointer || dest.IsInterface) return nullptr;
        const TypeAndValue& srcTv = src.TypeAndValue;
        if (!srcTv.IsAlias || srcTv.Pointer || !IsCxxRecord(srcTv.TypeName)) return nullptr;
        // IsAliasValue is the discriminator: the address must be the borrow the call handed back,
        // never a temp alloca holding a COPY of the referent.
        if (src.Storage == nullptr || !src.Storage->getType()->isPointerTy()) return nullptr;
        if (!IsAliasValue(src.Storage)) return nullptr;
        if (dest.TypeName == srcTv.TypeName) return src.Storage;
        // A different destination class only binds when it is a PUBLIC base of the referent;
        // anything else keeps the caller's refusal rather than aliasing an unrelated layout.
        if (!IsCxxRecord(dest.TypeName)) return nullptr;
        if (RejectCxxAmbiguousBaseConversion(srcTv.TypeName, dest.TypeName)) return src.Storage;
        uint64_t offset = 0;
        bool inaccessible = false;
        if (FindCxxBaseOffset(srcTv.TypeName, dest.TypeName, offset, inaccessible))
            return EmitCxxBaseAdjust(src.Storage, offset);
        if (!inaccessible) return nullptr;
        // Found behind a non-public base: AdjustCxxPointerForStore owns that diagnostic.
        TypeAndValue srcAsPointer = srcTv;
        srcAsPointer.Pointer = true;
        return AdjustCxxPointerForStore(dest, srcAsPointer, src.Storage, destDesc);
    }

llvm::Value* LLVMBackend::EmitCxxVirtualCallee(const FunctionSymbol& candidate,
                                               llvm::Value* thisPtr,
                                               llvm::Value** adjustedThis)
{
        if (adjustedThis != nullptr) *adjustedThis = thisPtr;
        if (thisPtr == nullptr || candidate.Function == nullptr) return nullptr;
        auto it = cxxVirtualSlotByLinkage_.find(candidate.UniqueName);
        if (it == cxxVirtualSlotByLinkage_.end()) return nullptr;
        // Mirror MicrosoftCXXABI::adjustThisArgumentForVirtualFunctionCall for secondary vfptrs.
        // Both the vptr load and the virtual call use the adjusted subobject pointer.
        llvm::Value* dispatchThis = EmitCxxBaseAdjust(
            thisPtr, static_cast<uint64_t>(it->second.second));
        if (adjustedThis != nullptr) *adjustedThis = dispatchThis;
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        llvm::Value* vptr = builder->CreateLoad(ptrTy, dispatchThis, "vtable");
        llvm::Value* slot = builder->CreateGEP(ptrTy, vptr, builder->getInt64(it->second.first),
                                               "vfn.slot");
        return builder->CreateLoad(ptrTy, slot, "vfn");
    }

void LLVMBackend::EmitCxxArgumentBaseAdjust(const FunctionSymbol& candidate,
                                            std::vector<llvm::Value*>& argList,
                                            std::vector<NamedVariable>& matched)
{
    for (size_t i = 0; i < candidate.Parameters.size() && i < matched.size()
                    && i < argList.size(); ++i)
    {
        const TypeAndValue& pt = candidate.Parameters[i];
        const TypeAndValue at = CxxArrayArgumentPointer(matched[i], argList[i]);
        uint64_t off = 0;
        bool inaccessible = false;
        // B2ADJ: a C++ reference to a pointer is converted in its temp slot when lowered
        // (ConvertCxxPointerRefValue); argList[i] is that slot, so no offset is added here.
        const bool convertedAtBinding = pt.IsCxxRefToPointer || (pt.IsRvalueRef && pt.ElemPointer);
        if (!convertedAtBinding && ((IsCxxDerivedToBasePointer(at, pt) && !at.ElemPointer)
            || IsCxxDerivedToClangBasePointer(at, pt)))
        {
            argList[i] = LowerCxxPointerToBase(at.TypeName, pt.TypeName, false, argList[i],
                                               SpellType(*this, at), SpellType(*this, pt),
                                               "the argument");
        }
        else if (!convertedAtBinding && IsCxxDerivedToBasePointer(at, pt))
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
}

llvm::Value* LLVMBackend::EmitCxxMemberReceiverAdjust(const FunctionSymbol& candidate,
                                                      std::vector<llvm::Value*>& argList,
                                                      const std::vector<NamedVariable>& matched)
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
        llvm::Value* callee = EmitCxxVirtualCallee(candidate, argList[0], &adjustedThis);
        if (callee != nullptr) argList[0] = adjustedThis;
        return callee;
}

bool LLVMBackend::EmitCxxVirtualDelete(const std::string& typeName, llvm::Value* ptr)
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || info->dtorDeletingVtableIndex < 0 || ptr == nullptr) return false;
        // Refused: emit nothing, so the destructor never reaches the demand companion either.
        if (const std::string error = ValidateCxxVTableDeleteDemand(typeName); !error.empty())
        {
            LogError(error);
            return true;
        }
        AbiRecipe recipe;
        llvm::Function* proto = GetOrCreateCxxStructor(typeName, info->destructor, recipe);
        if (proto == nullptr) return false;
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        llvm::Value* vptr = builder->CreateLoad(ptrTy, ptr, "vtable");
        llvm::Value* slot = builder->CreateGEP(ptrTy, vptr,
                                               builder->getInt64(info->dtorDeletingVtableIndex),
                                               "vdel.slot");
        llvm::Value* fn = builder->CreateLoad(ptrTy, slot, "vdel");
        // The deleting destructor destroys the object AND releases its storage through the C++
        // deallocator, so no separate destructor call and no operator delete may follow. On
        // Itanium it has the complete-object destructor's signature; the Microsoft scalar
        // deleting destructor takes a flags word (bit 0 = release the storage) and returns this.
        if (targetWindows_)
        {
            auto* deletingTy = llvm::FunctionType::get(
                ptrTy, { ptrTy, builder->getInt32Ty() }, /*isVarArg*/ false);
            builder->CreateCall(deletingTy, fn, { ptr, builder->getInt32(1) });
        }
        else
            builder->CreateCall(proto->getFunctionType(), fn, { ptr });
        return true;
    }

// A specialization's CFlat identity is a MANGLED key ('std.vector$.p$.p$nest.Cell'), which is
// not writable source. Every user-facing message spells it back out.
/*
 * The namespace-scope operators of an in-scope header are harvested when it is walked; a friend
 * operator may not be (a record requested on demand publishes only its comparisons). So only a
 * specialization, an out-of-scope class, a class declaring a friend operator, or a class with a
 * base (whose namespace and friends ADL also searches) can hide one.
 */
bool LLVMBackend::CxxClassMayHaveUnregisteredOperators(const std::string& typeName) const
{
        if (typeName.find('$') != std::string::npos || typeName.find('<') != std::string::npos
            || generatedCxxRecords_.count(typeName) != 0)
            return true;
        auto it = cxxRecordEntries_.find(typeName);
        // A base class's namespace and hidden friends are associated too (ADL); stay conservative.
        return it == cxxRecordEntries_.end() || !it->second.inScope
            || it->second.hasFriendOperators || it->second.hasBases || it->second.hasVirtualBases;
}

// A class declaring a friend operator publishes only its homogeneous comparisons; a mixed-type
// friend (`operator==(const error_code&, const error_condition&)`) is found by ADL alone.
bool LLVMBackend::CxxClassDeclaresFriendOperators(const std::string& typeName) const
{
        auto it = cxxRecordEntries_.find(typeName);
        return it != cxxRecordEntries_.end() && it->second.hasFriendOperators;
}

std::string LLVMBackend::CxxDeletedOperatorError(const std::string& typeName,
                                                 const std::string& operatorName) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return {};
        const std::string name = "operator" + operatorName;
        if (std::any_of(record->second.members.begin(), record->second.members.end(),
                        [&](const auto& member) {
                            return member.name == name && member.isDeleted;
                        }))
            return "clang: overload resolution selected deleted operator '" + operatorName + "'";
        return {};
}

bool LLVMBackend::CxxHasDeletedAssignment(const std::string& typeName, bool useMove) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        return std::any_of(record->second.members.begin(), record->second.members.end(),
                           [&](const auto& member) {
            return member.isDeleted && (useMove ? member.isMoveAssign : member.isCopyAssign);
        });
}

// The operator=(T&&) clang picks for any non-const rvalue when an lvalue destination can use it: a
// deleted, not defaulted, non-const T&& with no `&&` ref-qualifier. A defaulted move that a member
// deletes is ignored by overload resolution, so it is not counted.
bool LLVMBackend::CxxHasDeletedRvalueAssignment(const std::string& typeName) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        return std::any_of(record->second.members.begin(), record->second.members.end(),
                           [&](const auto& member) {
            return member.isMoveAssign && member.isDeleted && !member.isDefaulted
                && (member.refQualifier == cflat_cinterop::CxxRefQualifierNone
                    || member.refQualifier == cflat_cinterop::CxxRefQualifierLValue)
                && member.paramTypes.size() > 1 && member.paramTypes[1].ends_with("&&")
                && !member.paramTypes[1].starts_with("const ");
        });
}

// Top-level cv on a by-value parameter spelling ("const T", "T const") does not change its type.
static std::string StripTopLevelCvSpelling(std::string text)
{
        for (bool changed = true; changed;)
        {
            changed = false;
            for (const char* q : { "const ", "volatile " })
                if (text.rfind(q, 0) == 0) { text.erase(0, std::strlen(q)); changed = true; }
            for (const char* q : { " const", " volatile" })
            {
                const size_t n = std::strlen(q);
                if (text.size() > n && text.compare(text.size() - n, n, q) == 0)
                { text.erase(text.size() - n); changed = true; }
            }
        }
        return text;
}

// A usable operator=(T) taking the class by value: it ties with operator=(T&&) for a prvalue.
bool LLVMBackend::CxxHasByValueAssignment(const std::string& typeName) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        const std::string spelling = CxxRecordCanonicalSpelling(typeName);
        return std::any_of(record->second.members.begin(), record->second.members.end(),
                           [&](const auto& member) {
            // A by-value parameter is recorded as a copy assignment, so only the spelling decides.
            return member.name == "operator=" && !member.isDeleted && !member.isMoveAssign
                && member.paramTypes.size() == 2
                && StripTopLevelCvSpelling(member.paramTypes[1]) == spelling
                && (member.refQualifier == cflat_cinterop::CxxRefQualifierNone
                    || member.refQualifier == cflat_cinterop::CxxRefQualifierLValue);
        });
}

std::string LLVMBackend::DisplayCxxClassName(const std::string& typeName) const
{
        TypeAndValue probe;
        probe.TypeName = typeName;
        return SpellDiagnosticType(*this, probe);
    }

bool LLVMBackend::CxxMemberLookupAmbiguous(const std::string& typeName,
                                            const std::string& memberName) const
{
        struct Candidate
        {
            std::string declaration;
            std::string subobject;
            bool isStatic = false;
        };
        struct Lookup
        {
            std::vector<Candidate> candidates;
            bool ambiguous = false;
        };

        std::function<Lookup(const std::string&, const std::string&,
                             std::unordered_set<std::string>)> find =
            [&](const std::string& owner, const std::string& subobject,
                std::unordered_set<std::string> active) -> Lookup {
            if (!active.insert(owner).second) return {};
            const auto record = cxxRecordEntries_.find(owner);
            const auto info = cxxClasses_.find(owner);
            if (record == cxxRecordEntries_.end() || info == cxxClasses_.end()) return {};

            Lookup direct;
            const bool directMethod = std::any_of(record->second.members.begin(),
                record->second.members.end(), [&](const auto& method) {
                    return method.name == memberName && !method.isUsingShadow;
                });
            // A field selected by using is flattened as direct, but excluded from declaredMemberNames.
            const bool directField = std::any_of(record->second.fields.begin(),
                record->second.fields.end(), [&](const auto& field) {
                    return !field.inherited && field.name == memberName;
                });
            const bool declared = directMethod || directField
                || std::find(record->second.declaredMemberNames.begin(),
                             record->second.declaredMemberNames.end(), memberName)
                   != record->second.declaredMemberNames.end();
            bool hasUsing = false;
            auto add = [&](const std::string& identity, bool isStatic) {
                direct.candidates.push_back({ identity, subobject, isStatic });
            };
            for (const auto& method : Pin(record->second.members))
            {
                if (method.name != memberName
                    || (method.kind != cflat_cinterop::RawCxxMember::Instance
                        && method.kind != cflat_cinterop::RawCxxMember::StaticMethod))
                    continue;
                const bool isStatic = method.kind == cflat_cinterop::RawCxxMember::StaticMethod;
                std::string identity = method.linkageName;
                if (identity.empty())
                {
                    identity = owner + ":" + method.name + ":" + method.retType;
                    for (const auto& param : method.paramTypes) identity += ":" + param;
                }
                add((isStatic ? "static:" : "method:") + identity, isStatic);
                hasUsing = hasUsing || method.isUsingShadow;
            }
            for (const auto& field : record->second.fields)
                if (!field.inherited && field.name == memberName)
                    add("field:" + owner + ":" + memberName, false);
            for (const auto& variable : record->second.staticVars)
                if (variable.name == memberName)
                    add("static-data:" + (variable.linkageName.empty()
                        ? owner + ":" + memberName : variable.linkageName), true);

            if (declared || hasUsing)
            {
                if (direct.candidates.empty())
                    add("decl:" + owner + ":" + memberName, false);
                return direct;
            }

            std::vector<std::vector<Candidate>> branches;
            for (const auto& base : info->second.bases)
            {
                const std::string baseName = ResolveCxxBaseIdentity(base);
                if (baseName.empty()) continue;
                const std::string nextSubobject = base.isVirtual
                    ? "virtual:" + baseName
                    : subobject + "/" + owner + "->" + baseName;
                Lookup inherited = find(baseName, nextSubobject, active);
                if (inherited.ambiguous) return inherited;
                if (!inherited.candidates.empty())
                    branches.push_back(std::move(inherited.candidates));
            }
            if (branches.empty()) return {};

            auto sameLookup = [](const std::vector<Candidate>& left,
                                 const std::vector<Candidate>& right) {
                std::map<std::string, std::set<std::string>> leftSet, rightSet;
                std::map<std::string, bool> staticByName;
                for (const Candidate& candidate : left)
                {
                    leftSet[candidate.declaration].insert(candidate.subobject);
                    staticByName[candidate.declaration] = candidate.isStatic;
                }
                for (const Candidate& candidate : right)
                {
                    rightSet[candidate.declaration].insert(candidate.subobject);
                    auto [it, inserted] = staticByName.emplace(
                        candidate.declaration, candidate.isStatic);
                    if (!inserted && it->second != candidate.isStatic) return false;
                }
                if (leftSet.size() != rightSet.size()) return false;
                for (const auto& [declaration, subobjects] : leftSet)
                {
                    auto it = rightSet.find(declaration);
                    if (it == rightSet.end()) return false;
                    if (!staticByName[declaration] && subobjects != it->second) return false;
                }
                return true;
            };
            for (size_t i = 0; i < branches.size(); ++i)
                for (size_t j = i + 1; j < branches.size(); ++j)
                    if (!sameLookup(branches[i], branches[j])) return { {}, true };
            Lookup merged;
            for (const auto& branch : branches)
                for (const Candidate& candidate : branch)
                    if (std::none_of(merged.candidates.begin(), merged.candidates.end(),
                        [&](const Candidate& existing) {
                            return existing.declaration == candidate.declaration
                                && existing.subobject == candidate.subobject;
                        }))
                        merged.candidates.push_back(candidate);
            return merged;
        };

        return find(typeName, "object:" + typeName, {}).ambiguous;
}

bool LLVMBackend::RejectAmbiguousCxxMemberLookup(const std::string& typeName,
                                                  const std::string& memberName)
{
        if (!CxxMemberLookupAmbiguous(typeName, memberName)) return false;
        const std::string className = DisplayCxxClassName(typeName);
        LogErrorMessage("member '{}' is ambiguous in C++ class '{}': found in more than one base class "
                        "(add a 'using' declaration in '{}' or qualify through a base)",
                        { memberName, className, className });
        return true;
}

bool LLVMBackend::RejectInaccessibleCxxMember(const std::string& typeName,
                                              const std::string& memberName,
                                              bool accessedThroughCurrentObject,
                                              bool deferElementCopySink,
                                              bool protectedOnly)
{
        EnsureCxxMemberProjected(typeName, memberName);
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return false;
        // A member of a class whose LAYOUT cflat could not reproduce reports the class, not the
        // member: nothing about such a type is bindable, so naming the reason is the useful answer.
        if (!info->layoutRefusal.empty()
            && (info->fieldAccess.count(memberName) != 0 || info->memberAccess.count(memberName) != 0))
            return RejectUnsupportedCxxLayout(typeName);
        if (info->ambiguousFieldNames.count(memberName) != 0)
        {
            const std::string className = DisplayCxxClassName(typeName);
            LogError(std::format(
                "member '{}' is ambiguous in C++ class '{}': found in more than one base class "
                "(add a 'using' declaration in '{}' or qualify through a base)",
                memberName, className, className));
            return true;
        }
        if (auto f = info->fieldAccess.find(memberName); f != info->fieldAccess.end())
        {
            if (f->second == cflat_cinterop::AccessPublic) return false;
            if (f->second == cflat_cinterop::AccessProtected
                && CxxProtectedAccessAllowed(typeName, accessedThroughCurrentObject)) return false;
            // An inherited field behind a private/protected base: name the base, as clang does.
            if (ReportCxxMemberThroughNonPublicBase(typeName, memberName)) return true;
            LogError(std::format("field '{}' of C++ class '{}' is {}",
                                 memberName, DisplayCxxClassName(typeName),
                                 f->second == cflat_cinterop::AccessPrivate ? "private" : "protected"));
            return true;
        }
        if (auto ma = info->memberAccess.find(memberName); ma != info->memberAccess.end()
            && ma->second == cflat_cinterop::AccessProtected)
        {
            if (CxxProtectedAccessAllowed(typeName, accessedThroughCurrentObject)) return false;
            if (ReportCxxMemberThroughNonPublicBase(typeName, memberName)) return true;
            LogErrorMessage("member '{}' of C++ class '{}' is protected",
                            { memberName, DisplayCxxClassName(typeName) });
            return true;
        }
        if (protectedOnly) return false;
        if (auto m = info->refusedMembers.find(memberName); m != info->refusedMembers.end())
        {
            std::string refusal = m->second;
            if (TryBindRefusedCxxMember(typeName, memberName)) return false;
            // NOINC2: a one-shot definitions retry may have replaced the missing-body refusal
            // with the clang verdict on that body; report the verdict.
            if (!UseCxxIncrementalRequests() && refusal.starts_with("has no definition cflat can reach:"))
                if (const CxxClassInfo* now = GetCxxClassInfo(typeName); now != nullptr)
                    if (auto verdict = now->refusedMembers.find(memberName);
                        verdict != now->refusedMembers.end()
                        && verdict->second.starts_with("cannot be instantiated"))
                        refusal = verdict->second;
            /*
             * A refusal only speaks when NO overload of that name was bound. A libc++ class
             * commonly has one bindable overload and one cflat cannot express (`append(const
             * char*)` next to `append(initializer_list<char>)`); reporting the refused one would
             * make the callable overload unreachable.
             */
            auto hasBoundMethod = [&](const std::string& name) {
                auto functions = functionTable.find(name);
                return functions != functionTable.end()
                    && std::any_of(functions->second.begin(), functions->second.end(),
                        [&](const FunctionSymbol& candidate) {
                            return candidate.IsCxx && candidate.IsMethod
                                && candidate.Function != nullptr
                                && !candidate.Parameters.empty()
                                && candidate.Parameters.front().TypeName == typeName;
                        });
            };
            if (hasBoundMethod(memberName))
                return false;
            auto staticFunctions = functionTable.find(typeName + "." + memberName);
            if (staticFunctions != functionTable.end()
                && std::any_of(staticFunctions->second.begin(), staticFunctions->second.end(),
                    [](const FunctionSymbol& candidate) {
                        return candidate.IsCxx && !candidate.IsMethod
                            && candidate.Function != nullptr;
                    }))
                return false;   // static
            // The call site names the deleted element copy once it has seen the argument.
            if (deferElementCopySink && IsCxxElementCopySinkRefusal(typeName, memberName))
                return false;
            if (refusal == "is deleted")
                LogError("clang: attempt to use a deleted function");
            LogError(std::format("member '{}' of C++ class '{}' {}", memberName,
                                 DisplayCxxClassName(typeName), refusal));
            return true;
        }
        // An inherited member refused on its base (a lazy std::function signature) binds here.
        if (info->hasBases && !FindCxxBaseMethods(typeName, memberName).empty())
            TryBindRefusedCxxBaseMember(typeName, memberName);
        return false;
    }

/*
 * `struct D : private B` with a public `B::K`: C++ finds K and refuses the ACCESS, so "'K' is not
 * a member" is wrong. Called only where a use of `memberName` on `typeName` already failed; logs
 * the inaccessible-base diagnostic and returns true when the name is declared in a base reached
 * only through a private or protected base-specifier.
 */
std::string LLVMBackend::CxxMemberThroughNonPublicBaseNote(const std::string& typeName,
                                                           const std::string& memberName)
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || info->bases.empty()) return {};
        auto declares = [&](const std::string& owner) {
            EnsureCxxMemberProjected(owner, memberName);
            const CxxClassInfo* ownerInfo = GetCxxClassInfo(owner);
            if (ownerInfo == nullptr) return false;
            // Declared BY owner: the access maps also hold inherited entries, which must not hide
            // the base that declares them.
            if (auto record = cxxRecordEntries_.find(owner); record != cxxRecordEntries_.end())
            {
                const CRecordEntry& r = record->second;
                if (std::any_of(r.fields.begin(), r.fields.end(), [&](const CRecordFieldEntry& f) {
                        return !f.inherited && f.name == memberName; })
                    || std::any_of(r.members.begin(), r.members.end(), [&](const auto& m) {
                        return m.name == memberName; })
                    || std::any_of(r.staticVars.begin(), r.staticVars.end(), [&](const auto& v) {
                        return v.name == memberName; }))
                    return true;
            }
            if (std::any_of(ownerInfo->directMethods.begin(), ownerInfo->directMethods.end(),
                            [&](const CxxClassInfo::Method& m) { return m.raw.name == memberName; }))
                return true;
            if (std::find(ownerInfo->staticMethodNames.begin(), ownerInfo->staticMethodNames.end(),
                          memberName) != ownerInfo->staticMethodNames.end())
                return true;
            const std::string qualified = owner + "." + memberName;
            return GlobalVariableStorage(qualified) != nullptr || GetFunction(qualified) != nullptr;
        };
        // First base-specifier on the path that is not public: (derived, base, access).
        struct Blocked { std::string derived, base; int access; };
        std::optional<Blocked> found;
        bool publicPath = false;
        std::unordered_set<std::string> visited;
        std::function<void(const std::string&, const std::optional<Blocked>&)> walk =
            [&](const std::string& current, const std::optional<Blocked>& blocked) {
            if (publicPath || !visited.insert(current).second) return;
            const CxxClassInfo* currentInfo = GetCxxClassInfo(current);
            if (currentInfo == nullptr) return;
            for (const CxxClassInfo::BaseRef& base : currentInfo->bases)
            {
                const std::string baseName = ResolveCxxBaseIdentity(base);
                if (baseName.empty()) continue;
                std::optional<Blocked> next = blocked;
                if (!next && base.access != cflat_cinterop::AccessPublic)
                    next = Blocked{ current, baseName, base.access };
                if (declares(baseName))
                {
                    if (!next) publicPath = true;
                    else if (!found) found = next;
                    continue;   // the nearest declaration hides anything further up
                }
                walk(baseName, next);
            }
        };
        // A declaration directly in typeName hides every base declaration of the name, so the
        // failure is the derived member's own (private field, unmatched overload), not the base.
        if (declares(typeName)) return {};
        walk(typeName, std::nullopt);
        if (publicPath || !found) return {};
        return std::format("member '{}' of C++ class '{}' is inaccessible: '{}' is a {} base of '{}'",
                           memberName, DisplayCxxClassName(typeName),
                           DisplayCxxClassName(found->base),
                           found->access == cflat_cinterop::AccessPrivate ? "private" : "protected",
                           DisplayCxxClassName(found->derived));
    }

bool LLVMBackend::ReportCxxMemberThroughNonPublicBase(const std::string& typeName,
                                                      const std::string& memberName)
{
        std::string note = CxxMemberThroughNonPublicBaseNote(typeName, memberName);
        if (note.empty()) return false;
        LogError(note);
        return true;
    }

bool LLVMBackend::CxxProtectedAccessAllowed(const std::string& typeName,
                                            bool accessedThroughCurrentObject) const
{
        if (!accessedThroughCurrentObject || cppStructAccessContext_.empty()) return false;
        uint64_t offset = 0;
        bool inaccessible = false;
        return FindCxxBaseOffset(cppStructAccessContext_, typeName, offset, inaccessible)
            && !inaccessible;
    }

int LLVMBackend::CxxSelectedMethodAccess(const std::string& typeName, const std::string& linkageName,
                                         std::set<std::string>& visited) const
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || !visited.insert(typeName).second) return -1;
        for (const auto& method : info->directMethods)
            if (!linkageName.empty() && method.raw.linkageName == linkageName) return method.raw.access;
        for (const auto& base : info->bases)
            if (const int access = CxxSelectedMethodAccess(base.name, linkageName, visited); access >= 0)
                return access;
        return -1;
    }

size_t LLVMBackend::CxxBaseSubobjectCount(const std::string& derivedType,
                                          const std::string& baseType) const
{
        if (derivedType.empty() || baseType.empty()) return 0;
        const CxxClassInfo* derived = GetCxxClassInfo(derivedType);
        if (derived == nullptr || !derived->layoutRefusal.empty()) return 0;
        std::unordered_set<std::string> subobjects;
        std::vector<std::string> active;
        std::function<void(const std::string&, const std::string&)> visit =
            [&](const std::string& current, const std::string& identity) {
            if (current == baseType)
            {
                subobjects.insert(identity);
                return;
            }
            if (std::find(active.begin(), active.end(), current) != active.end()) return;
            const CxxClassInfo* info = GetCxxClassInfo(current);
            if (info == nullptr || !info->layoutRefusal.empty()) return;
            active.push_back(current);
            for (const CxxClassInfo::BaseRef& base : info->bases)
            {
                const std::string name = ResolveCxxBaseIdentity(base);
                if (name.empty()) continue;
                // Repeated routes to a virtual base share one subobject; later non-virtual
                // edges still distinguish separate descendants within that virtual base.
                const std::string nextIdentity = base.isVirtual
                    ? "virtual:" + name
                    : identity + "/" + current + "->" + name;
                visit(name, nextIdentity);
            }
            active.pop_back();
        };
        visit(derivedType, "object:" + derivedType);
        return std::min<size_t>(2, subobjects.size());
}

std::string LLVMBackend::CxxInheritedMemberOwner(const std::string& receiverType,
                                                  const FunctionSymbol& candidate) const
{
        if (!candidate.IsCxx || !candidate.IsMethod || candidate.UniqueName.empty()) return {};
        auto declaresCandidate = [&](const std::string& owner) {
            const CxxClassInfo* info = GetCxxClassInfo(owner);
            return info != nullptr
                && std::any_of(info->directMethods.begin(), info->directMethods.end(),
                    [&](const CxxClassInfo::Method& method) {
                        return !method.raw.isUsingShadow
                            && method.raw.linkageName == candidate.UniqueName;
                    });
        };
        if (!candidate.CxxInheritedOwner.empty()
            && candidate.CxxInheritedOwner != receiverType
            && declaresCandidate(candidate.CxxInheritedOwner))
            return candidate.CxxInheritedOwner;
        const CxxClassInfo* receiver = GetCxxClassInfo(receiverType);
        const bool usingCandidate = receiver != nullptr
            && std::any_of(receiver->directMethods.begin(), receiver->directMethods.end(),
                [&](const CxxClassInfo::Method& method) {
                    return method.raw.isUsingShadow
                        && method.raw.linkageName == candidate.UniqueName;
                });
        if (!usingCandidate) return {};
        for (const auto& [owner, info] : cxxClasses_)
            if (owner != receiverType && IsCxxBaseOf(owner, receiverType)
                && declaresCandidate(owner))
                return owner;
        return {};
}

/*
 * Publish one imported C++ class's callable surface.
 *
 * Instance methods land in functionTable under their BARE name with 'this' as the first
 * parameter, which is exactly the shape CFlat's own struct methods have - so `obj.method(a)` and
 * `ptr.method(a)` dispatch through the existing member-call path with no new lowering. Static
 * methods and out-of-line static data members are published under the dotted type name
 * ("ns.Class.member"), the same spelling the free-function path already uses for namespaces.
 * Constructors and the destructor are NOT user-callable names; they go into CxxClassInfo, which
 * lifetime codegen reads.
 *
 * Nothing is refused silently: a member CFlat cannot bind (virtual, deleted, inaccessible, only
 * inline-defined in the header) is recorded in refusedMembers so the use site can say why.
 */
// Record <-> C++ spelling maps for one imported record (forward map first-wins).
void LLVMBackend::RememberCxxRecordSpellings(const CRecordEntry& r)
{
        if (!r.canonicalCtype.empty())
        {
            std::string spelling = r.canonicalCtype;
            for (const char* tag : { "class ", "struct ", "union ", "enum " })
                if (spelling.rfind(tag, 0) == 0) { spelling.erase(0, strlen(tag)); break; }
            if (!spelling.empty() && cxxCflatToCxxSpelling_.count(r.name) == 0)
                cxxCflatToCxxSpelling_[r.name] = spelling;
            // Reverse direction: clang spells this class canonically in every member signature it
            // appears in (`push_back(const cppi::Tracked&)` inside a requested specialization), so
            // the C type mapper needs the spelling -> CFlat identity entry as well. Both the
            // tagged and untagged forms, since a signature may carry either.
            auto rememberSpelling = [&](const std::string& key) {
                auto found = cxxForeignTypeSpellings_.find(key);
                if (found == cxxForeignTypeSpellings_.end() || found->second == r.name)
                {
                    cxxForeignTypeSpellings_[key] = r.name;
                    return;
                }
                // A header walk can register several complete specializations under the same
                // argument-less shell. Once the exact '$' identity is available, prefer it for
                // this specialization unless the shell already spells the same arguments (the
                // intentional std.vector placeholder alias path).
                const size_t separator = r.name.find('$');
                if (separator == std::string::npos
                    || found->second != r.name.substr(0, separator)) return;
                auto shell = cxxCflatToCxxSpelling_.find(found->second);
                if (shell == cxxCflatToCxxSpelling_.end()
                    || StripCxxRecordTag(shell->second) != StripCxxRecordTag(spelling))
                    found->second = r.name;
            };
            rememberSpelling(SqueezeCxxSpelling(r.canonicalCtype));
            if (!spelling.empty()) rememberSpelling(SqueezeCxxSpelling(spelling));
        }
    }

void LLVMBackend::RegisterCxxClassMembers(const CRecordEntry& r, const std::string& fileForLsp,
                                          const std::string& memberFilter)
{
        // A nested request may store this record again; the members read below must outlive that.
        const auto pinnedMembers = r.members;
        if (!r.isCxx) return;
        const bool metadataOnly = memberFilter == "__metadata";
        StoreCxxRecordEntry(r.name, r);
        std::vector<bool> constrainedTwinMembers(pinnedMembers.size(), false);
        auto hasDefaults = [](const cflat_cinterop::RawCxxMember& member) {
            return std::any_of(member.defaultArgs.begin(), member.defaultArgs.end(),
                [](const cflat_cinterop::RawDefaultArg& arg) { return !arg.kind.empty(); });
        };
        auto sameDefaults = [](const auto& a, const auto& b) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (a[i].kind != b[i].kind || a[i].value != b[i].value) return false;
            return true;
        };
        for (size_t i = 0; i < pinnedMembers.size(); ++i)
        {
            const auto& a = pinnedMembers[i];
            if ((a.kind != cflat_cinterop::RawCxxMember::Instance
                    && a.kind != cflat_cinterop::RawCxxMember::StaticMethod)
                || a.isDeleted || a.variadic || a.linkageName.empty()
                || a.defaultArgs.size() != a.paramTypes.size()) continue;
            for (size_t j = i + 1; j < pinnedMembers.size(); ++j)
            {
                const auto& b = pinnedMembers[j];
                if (a.kind != b.kind || a.name != b.name || a.paramTypes != b.paramTypes
                    || a.retType != b.retType || a.isConst != b.isConst
                    || a.isVolatile != b.isVolatile || a.refQualifier != b.refQualifier
                    || a.isNoexcept != b.isNoexcept || a.isDeleted || b.isDeleted
                    || b.variadic || b.linkageName.empty()
                    || b.defaultArgs.size() != b.paramTypes.size()
                    || (a.access != cflat_cinterop::AccessPublic
                        || b.access != cflat_cinterop::AccessPublic)
                    || (a.linkageName == b.linkageName && a.line == b.line
                        && a.col == b.col && sameDefaults(a.defaultArgs, b.defaultArgs))
                    || (!hasDefaults(a) && !hasDefaults(b))) continue;
                constrainedTwinMembers[i] = true;
                constrainedTwinMembers[j] = true;
            }
        }
        for (const auto& member : pinnedMembers)
            if ((member.kind == cflat_cinterop::RawCxxMember::Instance
                    || member.kind == cflat_cinterop::RawCxxMember::StaticMethod)
                && member.access == cflat_cinterop::AccessPublic
                && !member.linkageName.empty()
                && member.defaultArgs.size() == member.paramTypes.size())
                for (size_t n = 0; n < member.defaultArgs.size(); ++n)
                    if (member.defaultArgs[n].kind != "unsupported"
                        && HasNonConstDefaultSuffix(member.defaultArgs, n))
                        RememberCxxDefaultWrapper(r.name, member.linkageName, n, true);
        // A class whose layout was REFUSED still needs its CxxClassInfo: that is where the refusal
        // text and the field list the diagnostic reads from live.
        // Empty C++ classes still have constructors/destructors and are valid foreign types.
        // Keep the initial header walk bounded; requested specializations carry a '$' in their
        // CFlat identity and are retained even when Clang reports no callable members.
        // Registered BEFORE the memberless early-out below: a plain aggregate with no members
        // of its own is still named by other signatures (`const cppi::RevOther&`), and without
        // this entry the type mapper cannot resolve that spelling and refuses the member.
        // A class imported from a C++ HEADER group also gets a C++ spelling, so it can be a
        // template argument (`cppt.Box<cppi.Tracked>`). A request already recorded its own
        // spelling, which is the one the request TU was built with - never overwrite it.
        // The REVERSE map is keyed by the full canonical spelling, so it is populated for every
        // record even when several records share one CFlat identity. Class template
        // specializations do: clang's qualified name for a specialization decl drops the
        // arguments, so every torch::nn::Cloneable<T> registers as 'torch.nn.Cloneable'. Only
        // the forward map (identity -> spelling) is first-wins.
        RememberCxxRecordSpellings(r);
        if (!metadataOnly && pinnedMembers.empty() && r.staticVars.empty() && r.layoutRefusal.empty()
            && r.name.find('$') == std::string::npos && !IsCxxForeignTypeRegistered(r.name)) return;

        CxxClassInfo info;
        std::set<std::string> alreadyRegisteredConstructorLinkages;
        if (!memberFilter.empty() && !metadataOnly)
        {
            auto existing = cxxClasses_.find(r.name);
            if (existing == cxxClasses_.end()) return;
            info = existing->second;
            if (memberFilter == "__ctor" || memberFilter == "__copy_move_ctor")
                for (const auto& ctor : info.constructors)
                    alreadyRegisteredConstructorLinkages.insert(ctor.linkageName);
        }
        else
        {
            info.isPolymorphic         = r.isPolymorphic;
            info.vtableDeleteVerdict   = r.vtableDeleteVerdict;
            info.hasClassDelete        = r.hasClassDelete;
            info.hasUsualClassDelete   = r.hasUsualClassDelete;
            info.hasBases              = r.hasBases;
            info.hasVirtualBases       = r.hasVirtualBases;
            info.isFinal               = r.isFinal;
            info.isAbstract            = r.isAbstract;
            info.layoutRefusal         = r.layoutRefusal;
            for (const auto& b : r.bases)
            {
                CxxClassInfo::BaseRef br;
                br.name = b.name; br.canonicalType = b.canonicalType;
                br.offsetBytes = b.offsetBytes; br.access = b.access;
                br.isVirtual = b.isVirtual;
                info.bases.push_back(std::move(br));
            }
            for (const auto& b : r.virtualBases)
            {
                CxxClassInfo::BaseRef br;
                br.name = b.name; br.canonicalType = b.canonicalType;
                br.offsetBytes = b.offsetBytes; br.access = b.access;
                br.isVirtual = true;
                info.virtualBases.push_back(std::move(br));
            }
            info.hasTrivialDefaultCtor = r.hasTrivialDefaultCtor;
            info.hasTrivialCopyCtor    = r.hasTrivialCopyCtor;
            info.hasTrivialCopyAssign  = r.hasTrivialCopyAssign;
            info.hasTrivialConstCopyAssign = r.hasTrivialConstCopyAssign;
            info.hasTrivialNonConstCopyAssign = r.hasTrivialNonConstCopyAssign;
            info.hasNonConstCopyAssign = r.hasNonConstCopyAssign;
            info.hasTrivialMoveAssign  = r.hasTrivialMoveAssign;
            info.hasTrivialDtor        = r.hasTrivialDtor;
            info.isTriviallyRelocatable = r.isTriviallyRelocatable;
            info.paramDestroyedInCallee = r.paramDestroyedInCallee;
            info.canPassInRegisters = r.canPassInRegisters;
            info.isEmptyRecord = r.isEmptyRecord;
            info.passedInFpRegisters = r.passedInFpRegisters;
            info.hasDeletedDefaultCtor = r.hasDeletedDefaultCtor;
            info.hasDeletedCopyCtor    = r.hasDeletedCopyCtor;
            info.hasDefaultCtor        = r.hasDefaultCtor;
            info.hasCopyCtor           = r.hasCopyCtor;
            info.hasCtorTemplate       = r.hasCtorTemplate;
            info.hasAssignTemplate     = r.hasAssignTemplate;
            info.moveAssignBindsConstRef = r.moveAssignBindsConstRef;
            info.moveAssignConstSourceBindsConstRef = r.moveAssignConstSourceBindsConstRef;
            info.isAggregate           = r.isAggregate;
            info.ambiguousFieldNames.insert(r.ambiguousFieldNames.begin(),
                                            r.ambiguousFieldNames.end());
            for (const auto& f : r.fields)
            {
                if (f.name.empty()) continue;
                info.fieldAccess[f.name] = f.access;
            }
            for (const auto& member : pinnedMembers)
            {
                if (member.kind != cflat_cinterop::RawCxxMember::Instance
                    && member.kind != cflat_cinterop::RawCxxMember::StaticMethod)
                    continue;
                auto access = info.memberAccess.find(member.name);
                if (access == info.memberAccess.end()) info.memberAccess[member.name] = member.access;
                else if (member.access < access->second) access->second = member.access;
            }
            for (const auto& variable : r.staticVars)
                info.memberAccess[variable.name] = variable.access;
        }
        if (metadataOnly)
        {
            cxxClasses_[r.name] = std::move(info);
            return;
        }

        // A member's declared type, mapped through the shared C spelling mapper. A pointer to a
        // KNOWN aggregate keeps its pointee (the mapper decays struct pointers to void*), which is
        // what makes a method returning `Other*` chain into `Other`'s own members.
        auto mapType = [&](const std::string& spelling, TypeAndValue& tv,
                           bool isReturn = false) -> bool {
            std::vector<uint64_t> dims;
            std::string elem = StripFixedArrayDims(spelling, dims);
            if (!MapCTypeToTypeAndValue(elem, tv, true)) return false;
            if (!tv.IsFunctionPointer && tv.Pointer && tv.TypeName == "void")
            {
                int ptrLevels = 0;
                std::string tag = AggregatePointeeTag(elem, ptrLevels);
                if (!tag.empty() && ptrLevels <= 2 && dataStructures.find(tag) != dataStructures.end())
                    tv.TypeName = tag;
            }
            if (!dims.empty()
                && SqueezeCxxSpelling(spelling).find("(*)[") == std::string::npos)
            {
                tv.ConstArraySize = dims[0];
                if (dims.size() > 1 || tv.Rare.engaged())
                    tv.Rare.mut().ConstInnerDimensions.assign(dims.begin() + 1, dims.end());
            }
            if (isReturn && !tv.Pointer && !tv.IsAlias && !tv.IsFunctionPointer
                && IsCxxRecord(tv.TypeName) && CxxSpellingHasTopLevelConst(spelling))
            {
                tv.IsCxxConstValueReturn = true;
                tv.ConstMask |= TypeAndValue::ConstBitAt(0);
            }
            return true;
        };

        /*
         * A `std::function<R(Args)>` member parameter or return is its requested std.function
         * specialization - the same mapping RegisterCSignatures gives a FREE function's
         * std::function parameter. It has to run BEFORE mapType, which answers void* for an
         * unknown class reference and would bind a parameter of the wrong shape.
         */
        auto mapStdFunction = [&](const std::string& spelling, bool isReturn, bool structorParam,
                                  TypeAndValue& tv, bool ownNamedMethod = false) {
            // std.function's OWN members (its copy/move constructors and assignment) keep the
            // shapes the specialization was registered with; retyping them here would rewrite
            // the surface the cast and copy paths already resolve against. A named method
            // (`swap(function&)`) has no such shape and maps like any other member.
            if (IsStdFunctionSpecialization(r.name) && !ownNamedMethod) return false;
            const std::string className = StdFunctionSpecializationForSpelling(spelling);
            if (className.empty()) return false;
            CxxReferenceKind refKind = CxxReferenceKind::None;
            CxxSpellingWithoutRef(spelling, &refKind);
            tv = TypeAndValue{};
            tv.TypeName = className;
            // A STRUCTOR's reference parameter keeps the pointer shape the construct-into-slot
            // path expects (markConstructorReference marks the lvalue one); a by-value one, and
            // every non-structor member parameter, crosses as the class the free path passes.
            if (structorParam && refKind != CxxReferenceKind::None) tv.Pointer = true;
            else tv.IsAlias = !isReturn || refKind == CxxReferenceKind::Lvalue;
            return true;
        };

        using Member = cflat_cinterop::RawCxxMember;

        // const/non-const overload pair: CFlat drops const, so both spell the same CFlat
        // signature. RULING: an lvalue prefers the non-const overload, and the const one is bound
        // only when it is the sole candidate. Decide that here, once, by signature key.
        // The key is the signature CFlat SEES: const is dropped, and `const T&` / `T&` / `T&&`
        // all lvalue references collapse onto `alias T`; T&& keeps a distinct rvalue-alias key.
        /*
         * A conversion function is published under the CFlat spelling of its target, which is the
         * name the explicit-cast path looks up ("operator int", "operator double"). A target the
         * type map cannot express keeps the C++ source name: CFlat has no way to spell that cast,
         * so no use site can reach the entry - it exists only as a recorded refusal.
         */
        auto memberRegName = [&](const Member& m) -> std::string {
            if (!m.isConversion) return m.name;
            TypeAndValue convRet;
            if (!mapType(m.retType, convRet)) return m.name;
            if (m.retType.find('&') != std::string::npos
                && IsCxxRecord(convRet.TypeName))
                return m.name;
            std::string spelling = convRet.IsPrimitive() && !convRet.Pointer
                ? CanonicalPrimitiveTypeName(ResolveTypeAlias(convRet.TypeName))
                : SpellType(*this, convRet);
            return spelling.empty() ? m.name : "operator " + spelling;
        };
        auto cflatSigKey = [&](const Member& m) {
            std::string key = memberRegName(m);
            // Conversion operators with different target reference/pointer shapes can share a
            // CFlat spelling; retain each target for conversion-sequence ranking.
            if (m.isConversion) key += "|convret=" + SqueezeCxxSpelling(m.retType);
            key += "|thisrq=" + std::to_string(m.refQualifier);
            for (size_t p = 1; p < m.paramTypes.size(); ++p)
            {
                CxxReferenceKind refKind = CxxReferenceKind::None;
                std::string t = CxxSpellingWithoutRef(m.paramTypes[p], &refKind);
                // Top-level const of a by-value parameter is not part of the signature; the
                // referent const of `T&` / `T&&` is (`f(R&&)` and `f(const R&&)` both rank).
                const bool constReferent = t.rfind("const ", 0) == 0;
                if (constReferent) t = t.substr(6);
                // `E (&)[N]` keeps its element const in the spelling (no trailing `&` to strip),
                // so `const E (&)[N]` and `E (&)[N]` would share one key without this tag.
                if (constReferent && (refKind == CxxReferenceKind::Lvalue
                                      || refKind == CxxReferenceKind::Rvalue
                                      || IsCxxArrayReferenceSpelling(m.paramTypes[p])))
                    t += "|const-referent";
                // CFlat drops pointee cv from its surface type, but C++ distinguishes `T*`
                // from `const T*` overloads. Keep both in the candidate set for C++ ranking.
                if (CxxSpellingHasConstPointee(m.paramTypes[p])) t += "|const-pointee";
                if (CxxSpellingHasVolatileTarget(m.paramTypes[p])) t += "|volatile-pointee";
                // A non-const lvalue `T&` and a by-value `T` share one CFlat surface type, but C++
                // ranks them apart (clang: ambiguous for an lvalue), so both stay in the set.
                if (refKind == CxxReferenceKind::Lvalue && !constReferent) t += "|lref";
                if (refKind == CxxReferenceKind::Rvalue) t += "|rvalue";
                else if (refKind == CxxReferenceKind::RefToPointer)
                {
                    // `T*&` and `T*const&` are distinct overloads once the cv under the ref is gone.
                    // `int* const volatile&` names the object const too: it must not collide with `int* volatile&`.
                    t += CxxParamIsConstRefToPointer(m.paramTypes[p])
                        || CxxSpellingHasTopLevelObjectConst(m.paramTypes[p]) ? "|constrefptr" : "|refptr";
                    // The reference's own volatile (`int* volatile&`) is a distinct overload from `int*&`.
                    if (CxxSpellingHasTopLevelObjectVolatile(m.paramTypes[p])) t += "|volatile-object";
                }
                key += "|" + t;
            }
            // An explicit conversion keeps its own key beside an implicit one of the same spelling.
            if (m.isConversion && m.isExplicit) key += "|explicit-conv";
            // `f(int)` and `f(int, ...)` are distinct overloads (both reach C++ ranking).
            if (m.variadic) key += "|va";
            return key;
        };
        using TwinWrapperKey = std::pair<std::string, size_t>;
        std::map<TwinWrapperKey, size_t> twinWrapperSourceByArity;
        auto hasDefaultSuffix = [](const Member& member, size_t first) {
            if (first >= member.defaultArgs.size()) return false;
            for (size_t i = first; i < member.defaultArgs.size(); ++i)
                if (member.defaultArgs[i].kind.empty()) return false;
            return true;
        };
        for (size_t i = 0; i < pinnedMembers.size(); ++i)
        {
            if (!constrainedTwinMembers[i]) continue;
            const Member& member = pinnedMembers[i];
            const std::string key = cflatSigKey(member);
            for (size_t n = 0; n < member.paramTypes.size(); ++n)
                if (hasDefaultSuffix(member, n))
                    twinWrapperSourceByArity.try_emplace({ key, n }, i);
            twinWrapperSourceByArity.try_emplace({ key, member.paramTypes.size() }, i);
        }
        for (const auto& [key, i] : twinWrapperSourceByArity)
        {
            const Member& member = pinnedMembers[i];
            RememberCxxDefaultWrapper(r.name, member.linkageName, key.second, true);
        }
        auto directMethodKey = [](const Member& m) {
            std::string key = m.name + "|" + m.retType + (m.isConst ? "|const" : "|mut")
                + (m.isVolatile ? "|volatile" : "")
                + "|rq=" + std::to_string(m.refQualifier);
            for (const auto& param : m.paramTypes) key += "|" + param;
            return key;
        };
        auto recordDirectMethod = [&](const Member& m) {
            if (m.kind != Member::Instance || m.isCopyAssign || m.isMoveAssign) return;
            const std::string key = directMethodKey(m);
            for (const auto& existing : info.directMethods)
                if (directMethodKey(existing.raw) == key) return;

            CxxClassInfo::Method method;
            method.ownerType = r.name;
            method.raw = m;
            TypeAndValue ret;
            if (!mapType(m.retType, ret, true))
            {
                method.spellable = false;
                info.directMethods.push_back(std::move(method));
                return;
            }
            std::vector<TypeAndValue> params;
            params.reserve(m.paramTypes.size());
            for (size_t p = 0; p < m.paramTypes.size(); ++p)
            {
                TypeAndValue tv;
                if (p == 0)
                {
                    tv.TypeName = r.name;
                    tv.Pointer = true;
                }
                else if (!mapType(m.paramTypes[p], tv))
                {
                    method.spellable = false;
                    info.directMethods.push_back(std::move(method));
                    return;
                }
                if (p != 0 && tv.IsFunctionPointer && tv.Pointer
                    && (tv.IsAlias || tv.IsRvalueRef))
                {
                    method.spellable = false;
                    info.directMethods.push_back(std::move(method));
                    return;
                }
                params.push_back(std::move(tv));
            }
            method.ret = ret;
            method.params = std::move(params);
            info.directMethods.push_back(std::move(method));
        };
        auto markConstructorReference = [&](const std::string& spelling, TypeAndValue& tv) {
            if (tv.IsFunctionPointer && tv.Pointer && (tv.IsAlias || tv.IsRvalueRef))
                tv.IsCxxRefToPointer = true;
            if (tv.Pointer && tv.TypeName == "void")
            {
                TypeAndValue remapped;
                bool representable = false;
                if (TryMapCxxForeignSpelling(spelling, remapped, representable) && representable)
                    tv.TypeName = remapped.TypeName;
                int ptrLevels = 0;
                const std::string tag = CxxRecordPointeeTag(spelling, ptrLevels);
                if (ptrLevels == 1
                    && (IsCxxRecord(tag) || IsCxxLazyAliasSpecialization(tag)))
                    tv.TypeName = tag;
            }
            CxxReferenceKind refKind = CxxReferenceKind::None;
            CxxSpellingWithoutRef(spelling, &refKind);
            if (refKind == CxxReferenceKind::RefToPointer && tv.Pointer
                && !tv.IsFunctionPointer)
            {
                if (tv.ElemPointer && !tv.IsCxxRefToPointer) tv.ElemPointer = false;
                tv.IsCxxRefToPointer = true;
                tv.IsAlias = true;
                tv.MarkCxxRef();
                tv.SetCxxConstRef(CxxParamIsConstRefToPointer(spelling));
                tv.ConstMask |= CxxSpellingPointeeConstMask(spelling, tv.ValuePointerDepth());
            }
            if (refKind == CxxReferenceKind::Lvalue && tv.Pointer
                && !tv.ElemPointer && !tv.IsFunctionPointer)
            {
                tv.IsAlias = true;
                tv.MarkCxxRef();
                tv.SetCxxConstRef(CxxParamIsConstLvalueReference(spelling));
            }
        };
        /*
         * Does this overload have a symbol cflat could call at all? CFlat drops `volatile` the way
         * it drops `const`, so libc++'s `volatile` and non-volatile twins (atomic's load / store /
         * exchange / fetch_add) collapse onto one CFlat signature - and only the twin that was
         * ODR-used has a body, the other losing its linkage name in the extractor. Electing the
         * bodiless one would refuse the member outright, so bindability outranks every other
         * preference below. Mirrors the per-member rejects in the registration loop that depend on
         * the overload rather than on its class.
         */
        auto hasReachableSymbol = [](const Member& m) {
            return m.bindRefusal.empty() && !m.isDeleted
                && !m.requiresConstructorWrapper && !m.needsLocalDefinition
                && m.abi.valid && !m.linkageName.empty();
        };
        std::map<std::string, size_t> instanceBySig;
        for (size_t i = 0; i < pinnedMembers.size(); ++i)
        {
            const Member& m = pinnedMembers[i];
            // Copy and move assignment are captured by FLAG, not by CFlat signature, and they
            // collapse onto the same key (`const T&` and `T&&` both drop to `T`) - deduping them
            // here would delete the move leg of every class that has one.
            if (m.kind != Member::Instance || m.isCopyAssign || m.isMoveAssign) continue;
            const std::string key = cflatSigKey(m);
            auto it = instanceBySig.find(key);
            if (it == instanceBySig.end()) { instanceBySig[key] = i; continue; }
            const Member& kept = pinnedMembers[it->second];
            // Prefer a non-const method over its const twin, and an lvalue-reference
            // parameterization over the rvalue-reference one (a const T& overload accepts both an
            // lvalue and a materialized temporary; a T&& overload accepts only the temporary).
            bool keptRvalue = false, mineRvalue = false;
            for (size_t p = 1; p < kept.paramTypes.size(); ++p)
                if (kept.paramTypes[p].size() > 1
                    && kept.paramTypes[p].compare(kept.paramTypes[p].size() - 2, 2, "&&") == 0)
                    keptRvalue = true;
            for (size_t p = 1; p < m.paramTypes.size(); ++p)
                if (m.paramTypes[p].size() > 1
                    && m.paramTypes[p].compare(m.paramTypes[p].size() - 2, 2, "&&") == 0)
                    mineRvalue = true;
            const bool keptBindable = hasReachableSymbol(kept);
            const bool mineBindable = hasReachableSymbol(m);
            if (keptBindable != mineBindable)         { if (mineBindable) it->second = i; }
            else if (kept.isConst && !m.isConst)      it->second = i;
            else if (kept.isVolatile && !m.isVolatile) it->second = i;
            else if (keptRvalue && !mineRvalue)       it->second = i;
        }

        // Registration names that have at least ONE implicit conversion declared: the set below
        // is explicit-only, so a mixed overload set keeps the implicit path open.
        std::set<std::string> implicitConversionNames;
        for (const Member& m : pinnedMembers)
            if (m.isConversion && !m.isExplicit)
                implicitConversionNames.insert(memberRegName(m));

        for (size_t i = 0; i < pinnedMembers.size(); ++i)
        {
            const Member& m = pinnedMembers[i];
            const bool isStructor = m.kind == Member::Constructor || m.kind == Member::Destructor;

            // Settled BEFORE the refusal checks so a private, deleted or otherwise unbindable
            // conversion is recorded under the same key the cast site will ask for.
            // `explicit operator P*()` beside `operator const P*()` registers apart, so implicit
            // lookups never reach it.
            const std::string cflatName = m.isConversion && m.isExplicit
                && implicitConversionNames.count(memberRegName(m)) != 0
                ? "__cflat_explicit_" + memberRegName(m) : memberRegName(m);
            const bool constrainedTwin = constrainedTwinMembers[i];
            if (memberFilter == "__copy_move_ctor" && m.kind == Member::Constructor
                && !m.isCopyCtor && !m.isMoveCtor)
                continue;
            if ((memberFilter == "__ctor" || memberFilter == "__copy_move_ctor")
                && m.kind == Member::Constructor
                && alreadyRegisteredConstructorLinkages.count(m.linkageName) != 0)
                continue;
            const bool registerConstViewData = m.kind == Member::Instance
                && m.name == "data" && m.isConst;
            bool constViewDataTwin = false;
            // A cv-qualified member twin uses the synthetic group name so receiver cv can rank it.
            bool cvOverloadTwin = false;
            if (m.isConversion && m.isExplicit
                && implicitConversionNames.count(cflatName) == 0)
                info.explicitConversions.insert(cflatName);
            // A renamed explicit conversion still answers to its spelled name (projection asks by it).
            if (!memberFilter.empty() && cflatName != memberFilter && memberRegName(m) != memberFilter
                && !(memberFilter == "__copy_move_ctor"
                     && m.kind == Member::Constructor)) continue;
            if (m.kind == Member::Instance && generatedCxxRecords_.count(r.name) != 0)
            {
                const auto generated = generatedCxxRecords_.find(r.name);
                if (generated->second.overrideNames.count(m.name) != 0) continue;
            }

            if (m.kind == Member::Instance || m.kind == Member::StaticMethod)
            {
                auto ma = info.memberAccess.find(cflatName);
                if (ma == info.memberAccess.end()) info.memberAccess[cflatName] = m.access;
                else if (m.access < ma->second)    ma->second = m.access;
                if (m.kind == Member::StaticMethod
                    && std::find(info.staticMethodNames.begin(), info.staticMethodNames.end(),
                                 cflatName) == info.staticMethodNames.end())
                    info.staticMethodNames.push_back(cflatName);
            }

            auto refuse = [&](const std::string& why) {
                std::string displayedWhy = why;
                if (displayedWhy.starts_with("cannot be instantiated")
                    && !m.refusalCause.empty())
                {
                    const std::string causeLine = CxxFirstDiagnosticLine(m.refusalCause);
                    if (!causeLine.empty())
                        displayedWhy += std::format(" (clang: {})", causeLine);
                }
                if (verbose)
                    std::cout << std::format("[verbose]   C++ member {}.{} not bound: {}\n",
                                             r.name, m.name, displayedWhy);
                if (isStructor) return;
                // An overload clang could not instantiate must not hide a sibling's retryable
                // refusal (an unrequested return type): the use site rebinds only on the latter.
                auto known = info.refusedMembers.find(cflatName);
                if (known == info.refusedMembers.end()) info.refusedMembers[cflatName] = displayedWhy;
                else if (known->second.starts_with("cannot be instantiated")
                         && !displayedWhy.starts_with("cannot be instantiated"))
                    known->second = displayedWhy;
            };
            recordDirectMethod(m);
            // Private ordinary instance methods follow the protected rule: a named lookup registers
            // them, so the selected-overload access check refuses a private pick. Special assignments
            // stay refused (an inaccessible copy-assign has no symbol to call).
            if (m.access == cflat_cinterop::AccessPrivate
                && (m.kind != Member::Instance || m.isCopyAssign || m.isMoveAssign
                    || (memberFilter.empty() && !m.isVirtual)))
            { refuse("is private");   continue; }
            if (m.access == cflat_cinterop::AccessProtected
                && (m.kind != Member::Instance || (memberFilter.empty() && !m.isVirtual)))
            { refuse("is protected"); continue; }
            if (m.isDeleted)
            {
                if (m.kind == Member::Constructor && m.isMoveCtor) info.hasDeletedMoveCtor = true;
                refuse("is deleted");
                // Ordinary deleted methods must participate in overload ranking. Special
                // members use their dedicated constructor/assignment metadata below.
                if (m.kind == Member::Constructor || m.isCopyAssign || m.isMoveAssign)
                    continue;
            }
            if (!m.bindRefusal.empty())   { refuse(m.bindRefusal);                       continue; }
            if (!r.layoutRefusal.empty() && m.kind != Member::StaticMethod)
            {
                refuse("belongs to a class whose layout cflat cannot reproduce");
                continue;
            }
            const std::string lazyStdFunctionKey = r.name + "."
                + (m.kind == Member::Constructor ? "__ctor#" + m.linkageName : m.name);
            // Operators stay eager: operator, compound and conversion lookups never rebind.
            const bool lazyStdFunctionCandidate = m.kind == Member::Constructor
                || ((m.kind == Member::Instance || m.kind == Member::StaticMethod)
                    && !m.name.starts_with("operator"));
            if (lazyStdFunctionCandidate
                && cxxLazyStdFunctionMemberBinds_.count(lazyStdFunctionKey) == 0
                && (IsTopLevelStdFunctionSpelling(m.retType)
                    || std::any_of(m.paramTypes.begin(), m.paramTypes.end(),
                        [](const std::string& spelling) {
                            return IsTopLevelStdFunctionSpelling(spelling);
                        })))
            {
                const std::string refusal = "has a std::function signature that could not be bound";
                if (m.kind == Member::Constructor)
                    info.refusedMembers["__ctor"] = refusal;
                else
                    refuse(refusal);
                continue;
            }
            // Variadic constructors take the wrapper path below (out-of-line or not). A variadic
            // ordinary member binds like an in-class one, whether or not its definition is inline.
            if (m.requiresConstructorWrapper
                || (m.variadic && m.kind == Member::Constructor))
            {
                continue;
            }
            /*
             * A class with VIRTUAL BASES has an implicit extra CONSTRUCTOR argument in every ABI
             * cflat targets - the MS is-most-derived flag, the Itanium VTT - and a direct call
             * passes neither. The extractor redirects such a constructor to a placement-new thunk
             * (CxxCtorNeedsVbaseThunk / CxxVbaseCtorThunkName), which is recognizable by its
             * linkage name. Anything that did NOT get one still has the raw symbol, so it stays
             * refused rather than emitting a call that seeds the vbtable from a garbage register.
             */
            if (m.kind == Member::Constructor && r.hasVirtualBases
                && !m.linkageName.starts_with(cflat_cinterop::kCxxVbaseCtorThunkPrefix))
            {
                refuse("belongs to a class with virtual bases, whose constructor takes an implicit "
                       "most-derived argument cflat does not pass");
                continue;
            }
            // A POINTER TO MEMBER has an ABI representation of its own (Itanium: a two-word
            // {ptr, adj} pair for a member function, a byte offset for a data member) and its own
            // invocation sequence; an ordinary function pointer is not a substitute. Name it
            // explicitly rather than letting the type mapper report "unsupported type".
            {
                bool memberPtr = m.retType.find("::*") != std::string::npos;
                for (const auto& pt : m.paramTypes)
                    if (pt.find("::*") != std::string::npos) memberPtr = true;
                if (memberPtr)
                {
                    refuse("uses a pointer to member, whose ABI representation and invocation "
                           "are not implemented (an ordinary function pointer is not equivalent)");
                    continue;
                }
            }
            // A VIRTUAL member is dispatched through the vtable. An all-inline hierarchy is
            // supported now (M7): clang emits the bodies AND the vtable into the companion module.
            // This only fires when no definition exists anywhere - no symbol in the bound library
            // and no body clang could emit - in which case the vtable slot would be empty.
            if (m.isVirtual && m.needsLocalDefinition)
                                          { refuse("is virtual and has no definition cflat can reach: neither an out-of-line symbol in the bound library nor a body clang could emit, so its vtable slot is empty"); continue; }
            if (m.isVirtual && m.covariantReturnNeedsAdjust)
                                          { refuse("has a covariant return type whose base conversion is not at offset zero, which needs a return-adjusting thunk cflat cannot synthesize (not supported yet)"); continue; }
            if (m.isVirtual && m.vtableIndex < 0)
                                          { refuse("is virtual but cflat could not determine its vtable slot"); continue; }
            // Inline bodies ARE emitted (M7). What is left here is a member with no body at all:
            // an implicit or defaulted special member Sema declined to define, or a template
            // member awaiting instantiation support.
            if (m.needsLocalDefinition && !m.isDeleted)
                                          { refuse("has no definition cflat can reach: clang emitted no body for it (an implicit, defaulted or template member)"); continue; }
            if (!m.abi.valid && !m.isDeleted)
                                          { refuse("has a signature clang could not arrange for this target"); continue; }
            if (m.linkageName.empty() && !m.isDeleted)
                                          { refuse("has no external linkage");            continue; }
            if (m.kind == Member::Instance && !m.isCopyAssign && !m.isMoveAssign)
            {
                auto it = instanceBySig.find(cflatSigKey(m));
                constViewDataTwin = it != instanceBySig.end() && it->second != i;
                if (constViewDataTwin && !registerConstViewData)
                {
                    const Member& kept = pinnedMembers[it->second];
                    cvOverloadTwin = (m.isConst != kept.isConst
                        || m.isVolatile != kept.isVolatile);
                    if (!cvOverloadTwin && !constrainedTwin)
                        continue;
                }
            }

            TypeAndValue ret;
            CxxReferenceKind returnRefKind = CxxReferenceKind::None;
            CxxSpellingWithoutRef(m.retType, &returnRefKind);
            const bool stdFunctionRet = !isStructor
                && mapStdFunction(m.retType, /*isReturn*/ true, /*structorParam*/ false, ret);
            if (!stdFunctionRet && !mapType(m.retType, ret, true))
            {
                refuse(IsLongDoubleSpelling(m.retType) && !IsCInteropLongDoubleSupported()
                    ? CInteropLongDoubleRefusal()
                    : std::format("returns unsupported type '{}'", m.retType));
                continue;
            }
            if ((returnRefKind == CxxReferenceKind::Lvalue
                 || returnRefKind == CxxReferenceKind::RefToPointer)
                && ret.Pointer
                && ret.TypeName == "void")
            {
                // An unknown T& or T*& is represented as void* by the scalar mapper. Do not turn
                // it into an alias void result: that would declare a different LLVM return type
                // from clang and report a misleading ABI mismatch.
                refuse(std::format("returns a reference to unsupported type '{}'", m.retType));
                continue;
            }
            /*
             * A C++ LVALUE REFERENCE return (`int &`, `std::string &` - what `operator[]` and
             * `back()` hand out) is a borrowed lvalue, which is exactly CFlat's `alias T`: the
             * callee returns a pointer (the Itanium representation, so the ABI is unchanged) and
             * the call site turns it back into storage, so `int x = v[0];` reads and `v[0] = 5;`
             * stores. Without this the result would be a bare `int *` and every use would need a
             * manual dereference. Structors and assignment operators keep their own shapes.
             */
            // A structor's parameters and an assignment operator's result keep the pointer shape
            // the construct-into-slot and assignment paths already expect.
            const bool aliasRefs = !isStructor && !m.isCopyAssign && !m.isMoveAssign;
            // A record whose struct type is still opaque (incomplete in this TU) cannot be a by-value LLVM argument.
            auto IsOpaqueReferentRecord = [&](const std::string& name) {
                auto rec = dataStructures.find(name);
                return rec != dataStructures.end() && rec->second.StructType != nullptr
                    && rec->second.StructType->isOpaque();
            };
            auto asAliasIfRef = [&](const std::string& spelling, TypeAndValue& tv,
                                    bool isReturn = false) {
                if (tv.Pointer && tv.TypeName == "void")
                {
                    TypeAndValue remapped;
                    bool representable = false;
                    if (TryMapCxxForeignSpelling(spelling, remapped, representable) && representable)
                        tv.TypeName = remapped.TypeName;
                    int ptrLevels = 0;
                    const std::string tag = CxxRecordPointeeTag(spelling, ptrLevels);
                    if (ptrLevels == 1
                        && (IsCxxRecord(tag) || IsCxxLazyAliasSpecialization(tag)))
                        tv.TypeName = tag;
                }
                CxxReferenceKind refKind = CxxReferenceKind::None;
                const std::string bare = CxxSpellingWithoutRef(spelling, &refKind);
                if (refKind == CxxReferenceKind::None) return;
                if (refKind == CxxReferenceKind::Rvalue
                    && (!isReturn || IsCxxRecord(tv.TypeName)
                        || IsCxxLazyAliasSpecialization(tv.TypeName))) return;
                if (!tv.Pointer || tv.IsFunctionPointer || tv.IsArrayView) return;
                // A T**& is already at its CFlat depth with the flag set by the mapper; peeling a
                // level here would turn it into a T*.
                if (tv.IsCxxRefToPointer)
                {
                }
                else if (tv.ElemPointer)
                {
                    std::string bareWithoutCv = bare;
                    for (const char* q : { "const", "volatile", "restrict", "__restrict",
                                           "__restrict__" })
                        EraseDeclaratorToken(bareWithoutCv, q);
                    if (bareWithoutCv.empty() || bareWithoutCv.back() != '*'
                        || std::count(bareWithoutCv.begin(), bareWithoutCv.end(), '*') != 1)
                        return;
                    tv.ElemPointer = false;
                    tv.IsCxxRefToPointer = true;
                }
                // A std::nullptr_t referent is the pointer-sized null itself: keep void* (the
                // free-function shape), never a `void` alias no LLVM parameter can carry.
                else if (tv.TypeName == "void" && CxxSpellingIsBareNullptrT(bare))
                    tv.IsCxxNullptrT = true;
                // An opaque (incomplete) referent has no by-value LLVM shape: keep the pointer.
                else if (!isReturn && IsOpaqueReferentRecord(tv.TypeName)) {}
                else
                    tv.Pointer = false;
                tv.IsAlias = true;
                tv.MarkCxxRef();
                tv.SetCxxConstRef(CxxParamIsConstLvalueReference(spelling)
                    || (refKind == CxxReferenceKind::Rvalue
                        && CxxRvalueReferenceIsConst(spelling))
                    || (tv.IsCxxRefToPointer && CxxParamIsConstRefToPointer(spelling)));
            };
            if (aliasRefs) asAliasIfRef(m.retType, ret, true);
            if (ret.Pointer && !ret.IsFunctionPointer)
                ret.ConstMask |= CxxSpellingPointeeConstMask(m.retType, ret.ValuePointerDepth());
            if (CxxSpellingHasVolatileTarget(m.retType))
                ret.IsCxxPointeeVolatile = true;
            if (aliasRefs) ret.RecordSpelledSinglePointerDepth();
            std::vector<TypeAndValue> params;
            bool paramsOk = true;
            size_t unmappableParam = m.paramTypes.size();
            for (size_t p = 0; p < m.paramTypes.size(); ++p)
            {
                TypeAndValue tv;
                if (p == 0 && m.kind != Member::StaticMethod)
                {
                    // 'this' is spelled as a pointer to the record itself, never as the decayed
                    // void* the string mapper produces for a struct pointer - the member-call path
                    // matches the receiver against Parameters[0].TypeName.
                    tv = TypeAndValue{};
                    tv.TypeName = r.name;
                    tv.Pointer = true;
                }
                // A std::function parameter crosses as its specialization by alias, exactly as
                // the free-function path passes one; the general mapper cannot express it.
                else if (mapStdFunction(m.paramTypes[p], /*isReturn*/ false, isStructor, tv,
                                        m.kind == Member::Instance && !m.name.starts_with("operator")))
                {
                }
                else if (!mapType(m.paramTypes[p], tv)
                         || (!tv.Pointer && !tv.IsFunctionPointer && tv.TypeName == "void")
                         || (!aliasRefs && tv.IsCxxRefToPointer && !tv.IsFunctionPointer))
                {
                    // A structor and an assignment operator keep a reference parameter in the raw
                    // extra-pointer shape, which a reference to a T** would need three levels for.
                    // A by-value spelling the mapper cannot express arrives as bare "void";
                    // an LLVM function type with a void parameter asserts (garbage in Release).
                    refuse(IsLongDoubleSpelling(m.paramTypes[p])
                            && !IsCInteropLongDoubleSupported()
                        ? CInteropLongDoubleRefusal()
                        : std::format("takes unsupported type '{}'", m.paramTypes[p]));
                    paramsOk = false;
                    unmappableParam = p;
                    break;
                }
                if (isStructor && m.kind == Member::Constructor)
                    markConstructorReference(m.paramTypes[p], tv);
                else if (aliasRefs) asAliasIfRef(m.paramTypes[p], tv);
                // An R&& to a record not yet projectable stays void* (asAliasIfRef keeps rvalue
                // params as-is); refuse it like the const R& twin so a later projection retries.
                if (aliasRefs && tv.Pointer && !tv.ElemPointer && !tv.IsFunctionPointer
                    && tv.TypeName == "void" && !tv.IsCxxNullptrT)
                {
                    CxxReferenceKind rk = CxxReferenceKind::None;
                    const std::string rb = CxxSpellingWithoutRef(m.paramTypes[p], &rk);
                    if (rk == CxxReferenceKind::Rvalue && rb.find('*') == std::string::npos
                        && !CxxSpellingIsBareNullptrT(rb) && rb.find("void") == std::string::npos)
                    {
                        refuse(std::format("takes unsupported type '{}'", m.paramTypes[p]));
                        paramsOk = false;
                        unmappableParam = p;
                        break;
                    }
                }
                // libc++ keeps vector<T*>::push_back's reference in the dependent
                // value_type spelling on some Clang versions, which canonicalizes without
                // exposing '&'. Its ABI is still the T*& slot shape.
                if (aliasRefs && !tv.IsCxxRefToPointer && tv.Pointer && tv.ElemPointer
                    && r.name.starts_with("std.vector$") && m.name == "push_back")
                {
                    tv.ElemPointer = false;
                    tv.IsCxxRefToPointer = true;
                    tv.IsAlias = true;
                }
                tv.VariableName = p < m.paramNames.size() && !m.paramNames[p].empty()
                    ? m.paramNames[p] : std::format("p{}", p);
                if (tv.Pointer && !tv.IsFunctionPointer)
                    tv.ConstMask |= CxxSpellingPointeeConstMask(m.paramTypes[p], tv.ValuePointerDepth());
                if (CxxSpellingHasVolatileTarget(m.paramTypes[p]))
                    tv.IsCxxPointeeVolatile = true;
                // The mapped LLVM type must be a legal function argument (never void, a bare
                // function type, or a non-first-class type): LLVM asserts, Release miscompiles.
                if (llvm::Type* lt = GetType(tv); lt == nullptr || !llvm::FunctionType::isValidArgumentType(lt))
                {
                    refuse(std::format("takes unsupported type '{}'", m.paramTypes[p]));
                    paramsOk = false;
                    unmappableParam = p;
                    break;
                }
                params.push_back(std::move(tv));
            }
            // A member whose omitted suffix contains a non-constant default gets an exact-arity
            // receiver-prefixed overload backed by a C++ forwarding body. The generated body is
            // outside the class, so only public members are eligible and const receivers retain
            // their declared constness in the wrapper's C++ parameter.
            const auto registerDefaultArityWrapper = [&](const std::vector<TypeAndValue>& prefix,
                                                         size_t n, bool forTwin) -> bool
            {
                if (m.linkageName.empty()
                    || m.defaultArgs.size() != m.paramTypes.size()) return false;
                if (m.kind != Member::Instance && m.kind != Member::StaticMethod) return false;
                const bool fullArity = n == m.paramTypes.size();
                if (n > m.defaultArgs.size() || (fullArity && !forTwin)) return false;
                if (!fullArity)
                {
                    if (n >= m.defaultArgs.size()) return false;
                    if (forTwin)
                    {
                        for (size_t p = n; p < m.defaultArgs.size(); ++p)
                            if (m.defaultArgs[p].kind.empty()) return false;
                    }
                    else if (m.defaultArgs[n].kind == "unsupported"
                             || !HasNonConstDefaultSuffix(m.defaultArgs, n)) return false;
                }
                const bool havePlan = m.abi.valid && m.abi.params.size() == m.paramTypes.size();
                const auto canWrap = [&](const TypeAndValue& t) {
                    return havePlan || t.Pointer || !dataStructures.count(t.TypeName);
                };
                if (!canWrap(ret)) return false;
                for (size_t i = 0; i < n; ++i)
                    if (!canWrap(prefix[i])) return false;
                const std::string wrapper = CxxDefaultWrapperName(m.linkageName, n);
                // Same spelling the full-arity registration below uses; computed here because the
                // unmappable-parameter path reaches this lambda before that declaration.
                const std::string wrapperRegName = m.kind == Member::StaticMethod
                    ? r.name + "." + cflatName
                    : cvOverloadTwin ? CxxConstTwinName(cflatName) : cflatName;
                if (m.kind == Member::StaticMethod)
                {
                    NoteCxxForeignNamespace(wrapperRegName);
                    for (size_t pos = 0;
                         (pos = wrapperRegName.find('.', pos)) != std::string::npos; ++pos)
                        RegisterNamespace(wrapperRegName.substr(0, pos));
                }
                cflat_cinterop::RawAbi wrapperPlan;
                if (havePlan)
                {
                    wrapperPlan = m.abi;
                    wrapperPlan.params.resize(n);
                    // The cross-check text describes the FULL arity; the truncated plan has no
                    // matching text, so the slot-by-slot build stands on its own.
                    wrapperPlan.fnTypeText.clear();
                    // The wrapper is a free extern "C" function: MS ABI puts its sret slot first,
                    // not after the receiver as for the member it forwards to.
                    wrapperPlan.ret.sretAfterThis = false;
                }
                std::string wrapperMismatch;
                CInteropDeclarationScope declaringFile(*this,
                    m.file.empty() ? fileForLsp : m.file);
                {
                    CxxAbiPlanScope wrapperAbi(*this, havePlan ? &wrapperPlan : nullptr,
                                               &wrapperMismatch);
                    CreateFunctionDeclaration(wrapperRegName, ret, prefix, /*external=*/true,
                        /*varargs=*/false, /*returnsOwned=*/false,
                        /*isMethod=*/m.kind == Member::Instance,
                        CallingConv::Cdecl, wrapper, /*isCxx=*/true, m.isNoexcept,
                        m.refQualifier);
                }
                if (!wrapperMismatch.empty())
                {
                    if (verbose)
                        std::cout << std::format(
                            "[verbose]   C++ default wrapper {} not bound: {}\n",
                            wrapper, wrapperMismatch);
                    return false;
                }
                if (auto wit = functionTable.find(wrapperRegName); wit != functionTable.end())
                    for (FunctionSymbol& sym : wit->second)
                        if (sym.External && sym.UniqueName == wrapper)
                        {
                            sym.IsCInteropDeclaration = true;
                            sym.IsCxxTemplateSpecialization = m.isTemplateSpecialization;
                            sym.DefaultArguments.clear();
                            sym.CxxRefQualifier = m.refQualifier;
                            sym.CxxVolatile = m.isVolatile;
                            sym.CxxConst = m.isConst;
                        }
                return true;
            };
            /*
             * An unmappable parameter that is DEFAULTED does not have to sink the whole member:
             * the shorter arity never names the type. torch::optim::Optimizer::step takes a
             * LossClosure (std::function<at::Tensor()>) cflat has no spelling for, but `opt.step()`
             * passes nothing - the generated wrapper applies the C++ default on the C++ side. Only
             * the arity that WOULD name the type stays refused, so passing one still says why.
             */
            if (!paramsOk)
            {
                if (!registerDefaultArityWrapper(params, unmappableParam, false)) continue;
                if (m.kind == Member::Instance) info.instanceMethodNames.push_back(cflatName);
                else if (m.kind == Member::StaticMethod
                         && std::find(info.staticMethodNames.begin(), info.staticMethodNames.end(),
                                      cflatName) == info.staticMethodNames.end())
                    info.staticMethodNames.push_back(cflatName);
                if (info.memberAccess.find(cflatName) == info.memberAccess.end())
                    info.memberAccess[cflatName] = m.access;
                continue;
            }

            bool twinForwarderBound = false;
            std::string twinForwarderLinkage;
            if (constrainedTwin)
            {
                const std::string twinKey = cflatSigKey(m);
                bool defaultWrappersBound = true;
                for (size_t n = 0; n < params.size(); ++n)
                {
                    auto source = twinWrapperSourceByArity.find({ twinKey, n });
                    if (source == twinWrapperSourceByArity.end() || source->second != i) continue;
                    std::vector<TypeAndValue> prefix(params.begin(), params.begin() + n);
                    if (!registerDefaultArityWrapper(prefix, n, true))
                    {
                        refuse("has a constrained overload whose default wrapper could not be bound");
                        defaultWrappersBound = false;
                        break;
                    }
                }
                if (!defaultWrappersBound) continue;
                auto fullSource = twinWrapperSourceByArity.find({ twinKey, params.size() });
                if (fullSource == twinWrapperSourceByArity.end() || fullSource->second != i)
                    continue;
                if (!registerDefaultArityWrapper(params, params.size(), true))
                {
                    refuse("has a constrained overload whose full-arity wrapper could not be bound");
                    continue;
                }
                twinForwarderBound = true;
                twinForwarderLinkage = CxxDefaultWrapperName(m.linkageName, params.size());
            }

            if (isStructor || m.isCopyAssign || m.isMoveAssign)
            {
                CxxClassInfo::Structor st;
                st.linkageName = m.linkageName;
                st.params = params;
                st.paramSpellings = m.paramTypes;
                // On Itanium/Darwin a structor hands 'this' back and an assignment operator
                // returns 'T&'. Declare the callee with the result clang actually emits: the
                // exported retType is "void" for a structor, which would mis-type the callee.
                if (isStructor && m.returnsThis)
                {
                    st.ret = TypeAndValue{};
                    st.ret.TypeName = r.name;
                    st.ret.Pointer = true;
                }
                else
                {
                    st.ret = ret;
                }
                st.isDefaultCtor = m.isDefaultCtor;
                st.isExplicit = m.isExplicit;
                st.isCopyCtor = m.isCopyCtor;
                st.isMoveCtor = m.isMoveCtor;
                st.isDeleted = m.isDeleted;
                st.isConstReceiver = m.isConst;
                st.rhsConstRef = m.isCopyAssign && m.paramTypes.size() > 1 && m.paramTypes[1].starts_with("const ");
                st.needsLocalDefinition = m.needsLocalDefinition;
                st.isNoexcept = m.isNoexcept;
                st.isTemplateSpecialization = m.isTemplateSpecialization;
                st.refQualifier = m.refQualifier;
                st.access = m.access;
                st.abi = m.abi;
                st.defaultArgs = m.defaultArgs;
                if (m.kind == Member::Constructor) info.constructors.push_back(std::move(st));
                else if (m.kind == Member::Destructor)
                {
                    info.destructor = std::move(st); info.hasDtor = true;
                    if (m.isVirtual)
                    {
                        info.dtorVtableIndex = m.vtableIndex;
                        info.dtorDeletingVtableIndex = m.vtableIndexDeleting;
                    }
                }
                else if (m.isCopyAssign)
                {
                    info.copyAssignOverloads.push_back(std::move(st));
                    info.copyAssign = info.copyAssignOverloads.back();
                    info.hasCopyAssign = true;
                }
                else
                {
                    info.moveAssignOverloads.push_back(std::move(st));
                    info.moveAssign = info.moveAssignOverloads.back();
                    info.hasMoveAssign = true;
                }
                continue;
            }

            const std::string regName = registerConstViewData && constViewDataTwin
                ? "__cflat_view_decay_const_data"
                : cvOverloadTwin ? CxxConstTwinName(cflatName)
                : m.kind == Member::StaticMethod ? r.name + "." + cflatName : cflatName;
            if (m.kind == Member::StaticMethod)
            {
                NoteCxxForeignNamespace(regName);
                for (size_t pos = 0; (pos = regName.find('.', pos)) != std::string::npos; ++pos)
                    RegisterNamespace(regName.substr(0, pos));
            }

            std::string abiMismatch;
            const std::string registrationLinkage = twinForwarderBound
                ? twinForwarderLinkage
                : m.linkageName.empty() && m.isDeleted
                ? std::format("__cflat_deleted_{}_{}", r.name, i) : m.linkageName;
            // The const `data()` beside a non-const one also ranks as its cv twin, so a const
            // receiver (`const std::vector<int*>&`) calls it as clang does.
            std::vector<std::string> regNames{ regName };
            if (registerConstViewData && constViewDataTwin)
                if (auto kept = instanceBySig.find(cflatSigKey(m));
                    kept != instanceBySig.end() && !pinnedMembers[kept->second].isConst)
                    regNames.push_back(CxxConstTwinName(cflatName));
            for (const std::string& name : regNames)
            {
                if (!twinForwarderBound)
                {
                    CInteropDeclarationScope declaringFile(*this, m.file.empty() ? fileForLsp : m.file);
                    CxxAbiPlanScope abiPlan(*this, m.isDeleted ? nullptr : &m.abi, &abiMismatch);
                    CreateFunctionDeclaration(name, ret, params, /*external=*/true, m.variadic,
                                              /*returnsOwned=*/false,
                                              /*isMethod=*/m.kind == Member::Instance,
                                              CallingConv::Cdecl, registrationLinkage, /*isCxx=*/true,
                                              m.isNoexcept, m.refQualifier, m.isDeleted);
                }
                if (!abiMismatch.empty()) break;
                if (auto fit = functionTable.find(name); fit != functionTable.end())
                    for (FunctionSymbol& sym : fit->second)
                        if (sym.External && sym.UniqueName == registrationLinkage)
                        {
                            sym.IsCInteropDeclaration = true;
                            sym.IsCxxTemplateSpecialization = m.isTemplateSpecialization;
                            if (twinForwarderBound) sym.DefaultArguments.clear();
                            else sym.DefaultArguments = m.defaultArgs;
                            sym.CxxRefQualifier = m.refQualifier;
                            sym.CxxVolatile = m.isVolatile;
                            sym.CxxConst = m.isConst;
                        }
            }
            // A member whose lowering clang disagrees with is refused HERE, at registration: the
            // use site reports why, and importing the class stays clean.
            if (!abiMismatch.empty()) { refuse(abiMismatch); continue; }
            if (m.isConversion)
            {
                const std::string callName = "__cflat_conversion_candidate$" + registrationLinkage;
                auto& candidates = functionTable[callName];
                if (std::none_of(candidates.begin(), candidates.end(), [&](const FunctionSymbol& sym) {
                        return sym.UniqueName == registrationLinkage;
                    }))
                    for (const std::string& name : regNames)
                        if (auto source = functionTable.find(name); source != functionTable.end())
                            for (const FunctionSymbol& sym : source->second)
                                if (sym.IsCInteropDeclaration && sym.UniqueName == registrationLinkage)
                                {
                                    FunctionSymbol alias = sym;
                                    alias.IsCInteropAlias = true;
                                    candidates.push_back(std::move(alias));
                                    RecordLastFunctionSymbol(callName);
                                    break;
                                }
            }
            // A member whose omitted suffix contains a non-constant default gets an exact-arity
            // receiver-prefixed overload backed by a C++ forwarding body. The generated body is
            // outside the class, so only public members are eligible and const receivers retain
            // their declared constness in the wrapper's C++ parameter.
            if (!constrainedTwin)
                for (size_t n = 0; n < params.size(); ++n)
                {
                    std::vector<TypeAndValue> prefix(params.begin(), params.begin() + n);
                    registerDefaultArityWrapper(prefix, n, false);
                }
            // A virtual member is called through the receiver's vptr at this slot; the
            // declaration above exists only to carry clang's arrangement and LLVM type.
            if (m.kind == Member::Instance && m.isVirtual)
                cxxVirtualSlotByLinkage_[m.linkageName] = { m.vtableIndex, m.vtableOffsetBytes };
            if (cvOverloadTwin) continue;
            if (m.kind == Member::Instance)
                info.instanceMethodNames.push_back(cflatName);
            else if (m.kind == Member::StaticMethod
                     && std::find(info.staticMethodNames.begin(), info.staticMethodNames.end(),
                                  cflatName) == info.staticMethodNames.end())
                info.staticMethodNames.push_back(cflatName);

            if (auto* s = GetSymbolSink())
            {
                std::string sig = SpellType(*this, ret) + " " + r.name + "." + cflatName + "(";
                bool first = true;
                for (size_t p = (m.kind == Member::Instance ? 1u : 0u); p < params.size(); ++p)
                {
                    if (!first) sig += ", ";
                    first = false;
                    sig += SpellType(*this, params[p]);
                }
                sig += ")";
                s->Register(SymbolKind::Function, r.name + "." + cflatName,
                            m.file.empty() ? fileForLsp : m.file, m.line, m.col < 0 ? 0 : m.col, sig);
            }
        }

        if (memberFilter.empty() || std::any_of(r.staticVars.begin(), r.staticVars.end(),
                [&](const auto& variable) { return variable.name == memberFilter; }))
        for (const auto& sv : r.staticVars)
        {
            if (!memberFilter.empty() && sv.name != memberFilter) continue;
            if (sv.access != cflat_cinterop::AccessPublic) continue;
            if (!sv.linkageName.empty()) cxxStaticMemberSymbols_.insert(sv.linkageName);
            if (!sv.initializerFailure.empty() && !sv.linkageName.empty())
                // "pending:<qualified C++ name>" = no clang text survived (reported earlier).
                cxxBodyChecks_[sv.linkageName] = sv.initializerFailure.starts_with("pending:")
                    ? "clang: initializer of '" + sv.initializerFailure.substr(8)
                        + "' failed to instantiate"
                    : "clang: " + sv.initializerFailure;
            TypeAndValue tv;
            if (!mapType(sv.ctype, tv)) continue;
            // A C++ reference static (`static int &r;`) is a slot holding the referent's address:
            // an lvalue of the referent, marked like a reference field.
            MarkCxxReferenceField(sv.ctype, tv, true);
            tv.RecordSpelledSinglePointerDepth();
            tv.ConstMask |= CxxSpellingPointeeConstMask(sv.ctype, tv.ValuePointerDepth());
            MarkCxxDeclaredConstField(tv, CxxSpellingHasTopLevelObjectConst(sv.ctype));
            const std::string regName = r.name + "." + sv.name;
            // A per-group static of an anonymous-namespace class: every import group that seeds the
            // class owns its own object, so a CFlat use of the member has no single referent.
            if (sv.linkageName.starts_with("__cflat_sv_"))
            {
                // The registry holds only classes declared directly in an unnamed namespace, so a
                // nested owner (TO.TI, nn.NC.In) is looked up by its nearest registered prefix.
                std::string owner = r.name;
                auto registered = [&](const std::string& name) {
                    return std::any_of(cxxImportGroups_.begin(), cxxImportGroups_.end(),
                        [&](const CxxImportGroup& g) { return g.anonymousNamespaceClassNames.count(name) != 0; });
                };
                while (!owner.empty() && !registered(owner))
                {
                    const size_t dot = owner.rfind('.');
                    owner = dot == std::string::npos ? std::string() : owner.substr(0, dot);
                }
                std::vector<std::string> reaching;
                for (const auto& g : cxxImportGroups_)
                    if (!owner.empty() && g.anonymousNamespaceClassNames.count(owner) != 0 && !g.headers.empty())
                        reaching.push_back(std::filesystem::path(g.headers.front()).filename().string());
                if (reaching.size() >= 2)
                {
                    cxxBindingRefusals_[regName] = std::format(
                        "'{}' is ambiguous: C++ static member '{}' of anonymous-namespace class '{}' has "
                        "one copy per import group, and the imports of '{}' and '{}' each reach it; "
                        "CFlat cannot tell which one is meant. Import them in one group so the member has "
                        "one copy: import cpp {{\"{}\", \"{}\"}};",
                        regName, sv.name, DisplayCxxClassName(r.name), reaching[0], reaching[1],
                        reaching[0], reaching[1]);
                    globalNamedVariable.erase(regName);
                    constGlobalInts_.erase(regName);
                    constGlobalIntTypes_.erase(regName);
                    continue;
                }
            }
            if (auto rit = cxxBindingRefusals_.find(regName);
                rit != cxxBindingRefusals_.end()
                && rit->second.starts_with(std::format("'{}' is ambiguous:", regName)))
                continue;  // refused above on an earlier pass; never rebound
            if (globalNamedVariable.count(regName)) continue;
            for (size_t pos = 0; (pos = regName.find('.', pos)) != std::string::npos; ++pos)
                RegisterNamespace(regName.substr(0, pos));
            tv.VariableName = regName;
            llvm::Constant* init = nullptr;
            if (sv.isCompileTimeConstant)
            {
                llvm::Type* valueType = GetType(tv);
                if (valueType->isIntegerTy())
                    init = llvm::ConstantInt::get(
                        valueType,
                        llvm::APInt(valueType->getIntegerBitWidth(), (uint64_t)sv.constantValue,
                                    /*isSigned=*/true, /*implicitTrunc=*/true));
                else if (sv.isFloatConstant && valueType->isFloatingPointTy())
                    init = llvm::ConstantFP::get(valueType, sv.floatValue);
                else
                    continue;
            }
            auto* staticGlobal = CreateGlobalVariable(tv, init, /*threadLocal*/ false, /*userAlign*/ 0,
                                 /*externalDecl*/ !sv.isCompileTimeConstant,
                                 /*srcIsUnsigned*/ false, sv.linkageName);
            MarkCxxConstGlobal(staticGlobal);
            if (staticGlobal != nullptr && llvm::isa_and_nonnull<llvm::ConstantInt>(init)
                && !sv.foldedObjectSymbol.empty())
                cxxFoldedObjectSymbols_[staticGlobal->getName().str()] = sv.foldedObjectSymbol;
            // An in-class floating initializer is constexpr in C++, so it folds in C++ braces like a constexpr global.
            if (sv.isCompileTimeConstant && sv.isFloatConstant)
                staticGlobal->setMetadata("cflat.cxx.constexpr.float",
                    llvm::MDNode::get(*context, llvm::MDString::get(*context, "true")));
            if (!sv.isCompileTimeConstant)
                cxxStaticMemberSymbols_.insert(staticGlobal->getName().str());
            if (sv.isCompileTimeConstant)
            {
                SetCxxConstGlobalInt(regName, tv, init, sv.constantValue);
                SetCxxConstGlobalInt(staticGlobal->getName().str(), tv, init, sv.constantValue);
            }
            if (auto* s = GetSymbolSink())
                s->Register(SymbolKind::Variable, regName,
                            sv.file.empty() ? fileForLsp : sv.file, sv.line, sv.col < 0 ? 0 : sv.col,
                            SpellType(*this, tv) + " " + regName
                                + (sv.isCompileTimeConstant
                                    ? ConstIntValueSuffix(tv.TypeName, sv.constantValue) : ""));
        }

        CxxClassInfo& slot = cxxClasses_[r.name];
        if (!memberFilter.empty())
        {
            /*
             * A filtered projection runs lazily inside use sites that may hold Structor or Method
             * references into this entry (a selected ctor across `operator new` lookup). The
             * groups are append-only, so an unchanged group keeps its existing storage.
             */
            if (info.constructors.size() == slot.constructors.size())
                info.constructors.swap(slot.constructors);
            if (info.directMethods.size() == slot.directMethods.size())
                info.directMethods.swap(slot.directMethods);
            if (info.copyAssignOverloads.size() == slot.copyAssignOverloads.size())
            {
                info.copyAssignOverloads.swap(slot.copyAssignOverloads);
                std::swap(info.copyAssign, slot.copyAssign);
            }
            if (info.moveAssignOverloads.size() == slot.moveAssignOverloads.size())
            {
                info.moveAssignOverloads.swap(slot.moveAssignOverloads);
                std::swap(info.moveAssign, slot.moveAssign);
            }
            if (memberFilter != "__dtor") std::swap(info.destructor, slot.destructor);
        }
        slot = std::move(info);
        // A requested specialization can expose a member whose first signature mapping failed
        // because a nested by-value specialization was not registered yet. The normal use-site
        // retry cannot run for members called only from an inline C++ body (Stack::apply_batch is
        // one), so retry signature refusals once the owner is fully registered - but ONLY those
        // whose signature types are already known. Retrying a member that needs a NEW request
        // here made registration the transitive closure of every member's return and parameter
        // types (libtorch: one `torch::ones` call -> 400+ requests, 600+ clang TUs); a member
        // the program actually calls is retried at its use site instead.
        if (memberFilter.empty() && r.name.find('$') != std::string::npos)
        {
            std::vector<std::string> refused;
            for (const auto& [memberName, refusal] : cxxClasses_[r.name].refusedMembers)
                if ((refusal.starts_with("returns unsupported type '")
                     || refusal.starts_with("returns a reference to unsupported type '")
                     || refusal.starts_with("takes unsupported type '"))
                    && CxxRefusedMemberSignatureKnown(r, memberName))
                    refused.push_back(memberName);
            for (const std::string& memberName : refused)
            {
                const std::string guardKey = r.name + "." + memberName;
                if (!cxxRefusedMemberRebindInFlight_.insert(guardKey).second) continue;
                TryBindRefusedCxxMember(r.name, memberName);
                cxxRefusedMemberRebindInFlight_.erase(guardKey);
            }
        }
        }

bool LLVMBackend::IsUnmappedGlobalCxxClassSpelling(const std::string& spelling)
{
        if (spelling.empty() || std::isdigit((unsigned char)spelling[0])) return false;
        for (char ch : spelling)
            if (!std::isalnum((unsigned char)ch) && ch != '_') return false;
        TypeAndValue mapped;
        if (!MapCTypeToTypeAndValue(spelling, mapped, true)) return true;
        return mapped.Pointer && (mapped.TypeName.empty() || mapped.TypeName == "void")
            && dataStructures.find(spelling) == dataStructures.end();
}

bool LLVMBackend::IsCxxGlobalClassTemplateSpecializationSpelling(
        const std::string& spelling) const
{
        if (spelling.find("::") != std::string::npos) return false;
        const size_t templateOpen = spelling.find('<');
        if (templateOpen == std::string::npos) return false;
        const std::string base = spelling.substr(0, templateOpen);
        // A CFlat generic of the same name owns the spelling; never map a C++ layout onto it.
        return HasCxxClassTemplate(base) && !AnyGenericTypeTemplateNamed(base)
            && dataStructures.find(spelling) == dataStructures.end();
}

bool LLVMBackend::CxxRefusedMemberSignatureKnown(const CRecordEntry& record,
                                                 const std::string& memberName) const
{
        for (const auto& member : record.members)
        {
            if (member.name != memberName) continue;
            std::vector<std::string> spellings = member.paramTypes;
            spellings.push_back(member.retType);
            for (const std::string& raw : spellings)
            {
                const std::string spelling = CxxMemberValueSpelling(raw);
                // A generated user record is always known; a C++ specialization merely taking
                // one as an argument (std::reverse_iterator<__cflat_user::T **>) is not.
                const bool generatedUserRecord = spelling.find("__cflat_user::") != std::string::npos
                    && (spelling.find('<') == std::string::npos
                        || spelling.starts_with("__cflat_user::")
                        || spelling.starts_with("const __cflat_user::"));
                if ((spelling.find("::") == std::string::npos
                     && !IsCxxGlobalClassTemplateSpecializationSpelling(spelling))
                    || generatedUserRecord
                    || spelling.find("type-parameter-") != std::string::npos)
                    continue;
                const std::string identity = CanonicalCxxForeignIdentity(spelling);
                if (identity.empty()) continue;
                if (cxxClasses_.count(identity) == 0 && cxxForeignRequests_.count(identity) == 0)
                    return false;
            }
        }
        return true;
}

bool LLVMBackend::TryBindRefusedCxxMember(const std::string& typeName,
                                          const std::string& memberName,
                                          size_t constructorArgumentCount,
                                          const std::set<std::string>* lazyNestedOnly)
{
        const bool lazyNested = lazyNestedOnly != nullptr;
        EnsureCxxRecordProjected(typeName, false);
        EnsureCxxMemberProjected(typeName, memberName);
        auto infoIt = cxxClasses_.find(typeName);
        auto recordIt = cxxRecordEntries_.find(typeName);
        if (infoIt == cxxClasses_.end() || recordIt == cxxRecordEntries_.end()) return false;
        auto refusalIt = infoIt->second.refusedMembers.find(memberName);
        const bool missingSpecialMember = (memberName == "__ctor"
                                           || memberName == "__dtor")
            && std::any_of(recordIt->second.members.begin(), recordIt->second.members.end(),
                [&](const auto& member) {
                    const bool wanted = memberName == "__ctor"
                        ? member.kind == cflat_cinterop::RawCxxMember::Constructor
                        : member.kind == cflat_cinterop::RawCxxMember::Destructor;
                    return wanted
                        && member.needsLocalDefinition;
                });
        if (refusalIt == infoIt->second.refusedMembers.end() && !missingSpecialMember
            && !lazyNested)
            return TryBindRefusedCxxBaseMember(typeName, memberName);

        // The lazy-nested retry never reads the stored text: it is the name's FIRST refusal only.
        const std::string refusal = lazyNested || refusalIt == infoIt->second.refusedMembers.end()
            ? std::string() : refusalIt->second;
        if (refusal == "has a std::function signature that could not be bound")
        {
            auto ownerIt = cxxTypeOwnerGroup_.find(typeName);
            if (ownerIt == cxxTypeOwnerGroup_.end()) return false;
            CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, typeName);
            if (group.headers.empty()) return false;
            CxxRequestGroupScope groupScope(*this, &group);
            std::set<std::string> requestedSpellings;
            bool foundStdFunction = false;
            std::set<std::string> requestedConstructorKeys;
            for (const auto& member : Pin(recordIt->second.members))
            {
                if (member.name != memberName
                    || (member.kind != cflat_cinterop::RawCxxMember::Instance
                        && member.kind != cflat_cinterop::RawCxxMember::StaticMethod
                        && !(memberName == "__ctor"
                             && member.kind == cflat_cinterop::RawCxxMember::Constructor)))
                    continue;
                if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && constructorArgumentCount != static_cast<size_t>(-1))
                {
                    if (member.paramTypes.empty()) continue;
                    const size_t maxArgs = member.paramTypes.size() - 1;
                    size_t minArgs = maxArgs;
                    for (size_t p = 1; p < member.paramTypes.size(); ++p)
                        if (p < member.defaultArgs.size() && !member.defaultArgs[p].kind.empty())
                            --minArgs;
                    if (constructorArgumentCount < minArgs
                        || (!member.variadic && constructorArgumentCount > maxArgs))
                        continue;
                }
                if (member.kind == cflat_cinterop::RawCxxMember::Constructor)
                {
                    const bool hasStdFunction = IsTopLevelStdFunctionSpelling(member.retType)
                        || std::any_of(member.paramTypes.begin(), member.paramTypes.end(),
                            [](const std::string& spelling) {
                                return IsTopLevelStdFunctionSpelling(spelling);
                            });
                    const std::string key = typeName + ".__ctor#" + member.linkageName;
                    if (!hasStdFunction || cxxLazyStdFunctionMemberBinds_.count(key) != 0)
                        continue;
                    requestedConstructorKeys.insert(key);
                }
                auto requestIfStdFunction = [&](const std::string& spelling) {
                    if (!IsTopLevelStdFunctionSpelling(spelling)) return true;
                    foundStdFunction = true;
                    if (!requestedSpellings.insert(spelling).second) return true;
                    std::string requestError;
                    return !StdFunctionSpecializationForSpelling(spelling, &requestError).empty();
                };
                if (!requestIfStdFunction(member.retType)) return false;
                for (const std::string& spelling : member.paramTypes)
                    if (!requestIfStdFunction(spelling)) return false;
            }
            if (!foundStdFunction) return false;
            if (memberName == "__ctor")
                cxxLazyStdFunctionMemberBinds_.insert(requestedConstructorKeys.begin(),
                                                       requestedConstructorKeys.end());
            else
                cxxLazyStdFunctionMemberBinds_.insert(typeName + "." + memberName);
            const std::string file = recordIt->second.members.empty()
                ? std::string() : recordIt->second.members.front().file;
            RegisterCxxClassMembers(recordIt->second, file, memberName);
            auto rebound = cxxClasses_.find(typeName);
            if (rebound == cxxClasses_.end()) return false;
            const bool bound = memberName == "__ctor"
                ? std::any_of(rebound->second.constructors.begin(),
                              rebound->second.constructors.end(),
                    [&](const CxxClassInfo::Structor& ctor) {
                        return std::any_of(recordIt->second.members.begin(),
                                           recordIt->second.members.end(),
                            [&](const auto& raw) {
                                return raw.kind == cflat_cinterop::RawCxxMember::Constructor
                                    && raw.linkageName == ctor.linkageName
                                    && requestedConstructorKeys.count(
                                           typeName + ".__ctor#" + raw.linkageName) != 0;
                            });
                    })
                : std::find(rebound->second.instanceMethodNames.begin(),
                            rebound->second.instanceMethodNames.end(), memberName)
                        != rebound->second.instanceMethodNames.end()
                    || functionTable.count(typeName + "." + memberName) != 0;
            bool hasUnboundConstructor = false;
            if (memberName == "__ctor")
                for (const auto& raw : Pin(recordIt->second.members))
                    if (raw.kind == cflat_cinterop::RawCxxMember::Constructor
                        && (IsTopLevelStdFunctionSpelling(raw.retType)
                            || std::any_of(raw.paramTypes.begin(), raw.paramTypes.end(),
                                [](const std::string& spelling) {
                                    return IsTopLevelStdFunctionSpelling(spelling);
                                }))
                        && cxxLazyStdFunctionMemberBinds_.count(
                               typeName + ".__ctor#" + raw.linkageName) == 0)
                        hasUnboundConstructor = true;
            if (bound && !hasUnboundConstructor)
                rebound->second.refusedMembers.erase(memberName);
            return bound;
        }
        if (refusal == "is virtual but cflat could not determine its vtable slot")
            return TryBindRefusedCxxBaseMember(typeName, memberName);
        if (missingSpecialMember || refusal.starts_with("has no definition cflat can reach:"))
        {
            auto spellingIt = cxxCflatToCxxSpelling_.find(typeName);
            auto ownerIt = cxxTypeOwnerGroup_.find(typeName);
            if (spellingIt == cxxCflatToCxxSpelling_.end()
                || ownerIt == cxxTypeOwnerGroup_.end())
                return false;
            CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, typeName);
            if (group.headers.empty()) return false;
            CxxRequestGroupScope groupScope(*this, &group);
            // The missing body may return or take a class-template specialization that the
            // initial header walk never needed to lay out. Request those member types first so
            // the definition-enabled owner extraction can map the now-complete signature.
            if (auto record = cxxRecordEntries_.find(typeName);
                record != cxxRecordEntries_.end())
            {
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.name != memberName) continue;
                    std::vector<std::string> spellings = member.paramTypes;
                    spellings.push_back(member.retType);
                    for (const std::string& raw : spellings)
                    {
                        const std::string spelling = CxxMemberValueSpelling(raw);
                        if ((spelling.find("::") == std::string::npos
                             && !IsCxxGlobalClassTemplateSpecializationSpelling(spelling))
                            || spelling.find('<') == std::string::npos)
                            continue;
                        if (spelling.find("__cflat_user::") != std::string::npos
                            || spelling.find("type-parameter-") != std::string::npos)
                            continue;
                        TypeAndValue mapped;
                        bool mappedForeign = false;
                        if (TryMapCxxForeignSpelling(spelling, mapped, mappedForeign)
                            && mappedForeign)
                            continue;
                        const std::string identity = CanonicalCxxForeignIdentity(spelling);
                        if (identity.empty() || identity == typeName) continue;
                        std::string nestedError;
                        RequestCxxForeignType(identity, spelling, nestedError,
                                              /*needDefinitions*/ true,
                                              /*explicitInstantiation*/ true);
                    }
                }
            }
            auto instanceBound = [&]() {
                auto info = cxxClasses_.find(typeName);
                return info != cxxClasses_.end()
                    && std::find(info->second.instanceMethodNames.begin(),
                                 info->second.instanceMethodNames.end(), memberName)
                           != info->second.instanceMethodNames.end();
            };
            const bool wasBound = instanceBound();
            std::string error;
            const std::string previousBodyRequest = cxxMemberBodyRequest_;
            std::optional<std::string> previousRequest;
            const bool hadDefinition = cxxForeignDefinitions_.count(typeName) != 0;
            // An earlier definitions request (a by-value local) leaves an operator= body dormant:
            // force that body in incremental mode too.
            if (!UseCxxIncrementalRequests() || memberName == "operator=")
            {
                if (auto request = cxxForeignRequests_.find(typeName);
                    request != cxxForeignRequests_.end())
                    previousRequest = request->second;
                cxxForeignRequests_.erase(typeName);
                cxxForeignDefinitions_.erase(typeName);
                cxxMemberBodyRequest_ = memberName;
            }
            const bool requested = RequestCxxForeignType(typeName, spellingIt->second, error,
                                                         /*needDefinitions*/ true,
                                                         /*explicitInstantiation*/ true);
            cxxMemberBodyRequest_ = previousBodyRequest;
            if (!requested)
            {
                if (previousRequest) cxxForeignRequests_[typeName] = *previousRequest;
                if (hadDefinition) cxxForeignDefinitions_.insert(typeName);
                return false;
            }
            auto updated = cxxClasses_.find(typeName);
            if (updated == cxxClasses_.end()) return false;
            /*
             * One bound overload does not make the name bound: a sibling may now be refused for
             * a type no request registered yet (OrderedDict's operator[](size_t) returning its
             * nested Item &). Retry on that fresh refusal before reporting the name as rebound.
             */
            if (auto still = updated->second.refusedMembers.find(memberName);
                still != updated->second.refusedMembers.end()
                && !still->second.starts_with("has no definition cflat can reach:")
                && TryBindRefusedCxxMember(typeName, memberName, constructorArgumentCount))
                return true;
            updated = cxxClasses_.find(typeName);
            if (updated == cxxClasses_.end()) return false;
            if (instanceBound())
                return !wasBound || updated->second.refusedMembers.count(memberName) == 0;
            if (auto statics = functionTable.find(typeName + "." + memberName);
                statics != functionTable.end()
                && std::any_of(statics->second.begin(), statics->second.end(),
                               [](const FunctionSymbol& f) { return f.IsCxx && !f.IsMethod; }))
                return true;
            if (!UseCxxIncrementalRequests() && TryBindRefusedCxxBaseMember(typeName, memberName))
                return true;
            if (memberName == "__ctor") return !updated->second.constructors.empty();
            return memberName == "__dtor" && updated->second.hasDtor;
        }
        const bool unsupportedReturn = refusal.starts_with("returns unsupported type '")
            || refusal.starts_with("returns a reference to unsupported type '");
        const bool unsupportedParameter = refusal.starts_with("takes unsupported type '");
        const bool incompleteReturn = lazyNested || refusal.starts_with("returns '")
            && refusal.find("' by value, whose definition this translation unit does not have")
                   != std::string::npos;
        const bool incompleteParameter = refusal.starts_with("takes '")
            && refusal.find("' by value, whose definition this translation unit does not have")
                   != std::string::npos;
        if (!unsupportedReturn && !unsupportedParameter
            && !incompleteReturn && !incompleteParameter)
            return false;

        std::map<std::string, std::string> requests;
        std::set<std::string> successfulSpellings;
        // Return spelling -> the member returning it, for the access-free retry below. The requests
        // in between may store the record again, so the list is pinned for all of them.
        const auto pinnedMembers = recordIt->second.members;
        std::map<std::string, const cflat_cinterop::RawCxxMember*> returnMembers;
        // Clang's spelling -> the spelling a request (and every later wrapper) writes instead.
        std::map<std::string, std::string> requestSpellings;
        for (const auto& member : pinnedMembers)
        {
            if (member.name != memberName
                || (member.kind != cflat_cinterop::RawCxxMember::Instance
                    && member.kind != cflat_cinterop::RawCxxMember::StaticMethod)
                || (lazyNested && lazyNestedOnly->count(member.lazyNestedSpelling) == 0))
                continue;
            auto addSpelling = [&](const std::string& raw) {
                const std::string spelling = CxxMemberValueSpelling(raw);
                // A global-namespace class (MSVC's ::type_info behind `using ::type_info;` in std)
                // is spelled unqualified; request it like a qualified one.
                if (spelling.find("::") == std::string::npos
                    && !IsUnmappedGlobalCxxClassSpelling(spelling)
                    && !IsCxxGlobalClassTemplateSpecializationSpelling(spelling))
                    return;
                if (spelling.find("__cflat_user::") != std::string::npos
                    && GeneratedCxxPrefixForSpelling(spelling).empty())
                    return;
                if (spelling.find("type-parameter-") != std::string::npos)
                    return;
                TypeAndValue mapped;
                bool mappedForeign = false;
                const bool mapFound = TryMapCxxForeignSpelling(spelling, mapped, mappedForeign);
                if (mapFound && mappedForeign)
                {
                    successfulSpellings.insert(spelling);
                    return;
                }
                const std::string identity = CanonicalCxxForeignIdentity(spelling);
                if (!identity.empty())
                    requests.emplace(identity, spelling);
                if (!identity.empty() && &raw == &member.retType && raw.find('*') == std::string::npos
                    && !member.isConversion)
                    returnMembers.emplace(spelling, &member);
            };
            // A refusal can name only the first unmappable part of a dependent signature. For
            // example, Stack::apply_batch first reports its Example return before its vector
            // parameter is mapped. Request every class-template specialization in the complete
            // signature so the refreshed owner can bind the member in one retry.
            if (lazyNested)
            {
                // Only the selected signature's nested class: other spellings may be unrepairable.
                if (member.retType == member.lazyNestedSpelling) addSpelling(member.retType);
                for (const auto& spelling : member.paramTypes)
                    if (spelling == member.lazyNestedSpelling) addSpelling(spelling);
            }
            else if (unsupportedReturn || unsupportedParameter || incompleteReturn
                     || incompleteParameter)
            {
                addSpelling(member.retType);
                for (const auto& spelling : member.paramTypes) addSpelling(spelling);
            }
        }
        if (requests.empty() && successfulSpellings.empty()) return false;

        auto ownerIt = cxxTypeOwnerGroup_.find(typeName);
        if (ownerIt == cxxTypeOwnerGroup_.end()) return false;
        std::vector<size_t> dependencyGroups;
        auto addDependencyGroup = [&](const std::string& identity) {
            auto dependencyIt = cxxTypeOwnerGroup_.find(identity);
            if (dependencyIt == cxxTypeOwnerGroup_.end()
                || dependencyIt->second == ownerIt->second
                || dependencyIt->second >= cxxImportGroups_.size()
                || cxxImportGroups_[dependencyIt->second].headers.empty())
                return;
            if (std::find(dependencyGroups.begin(), dependencyGroups.end(), dependencyIt->second)
                == dependencyGroups.end())
                dependencyGroups.push_back(dependencyIt->second);
        };
        for (const auto& [identity, spelling] : requests)
        {
            addDependencyGroup(identity);
            const std::string squeezed = SqueezeCxxSpelling(spelling);
            for (const auto& [knownIdentity, knownSpelling] : cxxCflatToCxxSpelling_)
                if (squeezed.find(SqueezeCxxSpelling(knownSpelling)) != std::string::npos)
                    addDependencyGroup(knownIdentity);
        }
        CxxRequestGroup group = MakeCxxRequestGroup(ownerIt->second, dependencyGroups);
        if (group.headers.empty()) return false;
        CxxRequestGroupScope groupScope(*this, &group);
        std::string ownerSpelling;
        if (auto spelling = cxxCflatToCxxSpelling_.find(typeName);
            spelling != cxxCflatToCxxSpelling_.end())
            ownerSpelling = spelling->second;
        if (ownerSpelling.empty())
        {
            ownerSpelling = typeName;
            const size_t templateSep = ownerSpelling.find('$');
            if (templateSep != std::string::npos) ownerSpelling.erase(templateSep);
            for (size_t pos = 0; (pos = ownerSpelling.find('.', pos)) != std::string::npos; )
            { ownerSpelling.replace(pos, 1, "::"); pos += 2; }
        }
        for (const auto& [identity, spelling] : requests)
        {
            std::string error;
            if (RequestCxxForeignType(identity, spelling, error, /*needDefinitions*/ true,
                                      /*explicitInstantiation*/ true))
            {
                successfulSpellings.insert(spelling);
                continue;
            }
            /*
             * A member may return a class nested in a specialization whose NAME is private to it
             * (a range view's __iterator): C++ code outside the owner can use the type but never
             * spell it (clang refuses the request). Name it by the member call instead; every
             * later wrapper writes that spelling too. Only a failed request pays for this retry.
             */
            auto returning = returnMembers.find(spelling);
            if (returning == returnMembers.end() || spelling.find(">::") == std::string::npos)
                continue;
            const cflat_cinterop::RawCxxMember& owner = *returning->second;
            std::string call = owner.kind == cflat_cinterop::RawCxxMember::StaticMethod
                ? ownerSpelling + "::" + owner.name + "("
                : std::string("((") + (owner.isConst ? "const " : "") + ownerSpelling
                    + " *)nullptr)->" + owner.name + "(";
            const size_t firstParam =
                owner.kind == cflat_cinterop::RawCxxMember::StaticMethod ? 0 : 1;
            for (size_t p = firstParam; p < owner.paramTypes.size(); ++p)
            {
                if (p != firstParam) call += ", ";
                call += "static_cast<" + owner.paramTypes[p] + " &&>(*(__remove_reference_t("
                    + owner.paramTypes[p] + ") *)nullptr)";
            }
            call += ")";
            const std::string accessFree =
                std::string(cflat_cinterop::kCxxAccessFreeSpellingPrefix) + call + "))";
            std::string retryError;
            cxxForeignRequests_.erase(identity);
            if (activeCxxRequestGroup_ != nullptr)
                cxxForeignRequests_.erase(
                    identity + "|G" + CxxIncrementalGroupKey(*activeCxxRequestGroup_));
            if (RequestCxxForeignType(identity, accessFree, retryError, /*needDefinitions*/ true,
                                      /*explicitInstantiation*/ true))
            {
                successfulSpellings.insert(spelling);
                requestSpellings[spelling] = accessFree;
            }
        }
        if (successfulSpellings.empty()) return false;
        const std::string fileForLsp = recordIt->second.members.empty()
            ? std::string() : recordIt->second.members.front().file;
        const CxxClassInfo previousInfo = infoIt->second;
        const CRecordEntry previousRecord = recordIt->second;
        CRecordEntry reboundRecord = recordIt->second;
        if (incompleteReturn || incompleteParameter)
        {
            std::vector<CxxRequestItem> refreshItems;
            std::set<std::string> refreshNames;
            auto addRefreshItem = [&](const std::string& spelling) {
                if (spelling.find("::") == std::string::npos
                    || spelling.find('<') == std::string::npos)
                    return;
                const std::string identity = CanonicalCxxForeignIdentity(spelling);
                if (identity.empty() || identity == typeName || !refreshNames.insert(identity).second)
                    return;
                auto written = requestSpellings.find(spelling);
                refreshItems.push_back({ identity,
                    written == requestSpellings.end() ? spelling : written->second, true, true });
            };
            for (const auto& [identity, spelling] : requests)
            {
                auto written = requestSpellings.find(spelling);
                if (refreshNames.insert(identity).second)
                    refreshItems.push_back({ identity,
                        written == requestSpellings.end() ? spelling : written->second, true, true });
            }
            // A type used explicitly at the call site may already be registered by the time this
            // retry runs. It still must be a marker in the refreshed TU: otherwise Clang can keep
            // the owner's nested by-value return incomplete while recomputing its ABI.
            for (const std::string& spelling : successfulSpellings)
                addRefreshItem(spelling);
            refreshItems.push_back({ typeName, ownerSpelling, true, true });
            /*
             * A marker naming a generated [cpp] record needs its declaration in the TU. The live
             * group has it only if an earlier request parsed it there; when every earlier request
             * was served from the cache (a warm LSP analysis), it never did.
             */
            std::string refreshSpellings;
            for (const CxxRequestItem& item : refreshItems)
                refreshSpellings += item.cxxSpelling + "\n";
            const std::string refreshPrefix = GeneratedCxxPrefixForSpelling(refreshSpellings);
            cflat_cinterop::ExtractResult refreshed;
            std::string refreshError;
            if (RunCxxTypeRequests(group, refreshItems, {}, /*emitDefinitions*/ true,
                                    refreshed, refreshError, refreshPrefix))
            {
                std::vector<CRecordEntry> mapped;
                MapRawRecords(refreshed, mapped);
                for (const CRecordEntry& candidate : mapped)
                    if (candidate.name == typeName)
                    { reboundRecord = candidate; break; }
            }
        }
        for (auto& member : reboundRecord.members.mut())
        {
            if (member.name != memberName
                || (member.kind != cflat_cinterop::RawCxxMember::Instance
                    && member.kind != cflat_cinterop::RawCxxMember::StaticMethod))
                continue;
            auto wasRequested = [&](const std::string& raw) {
                const std::string spelling = CxxMemberValueSpelling(raw);
                return successfulSpellings.count(spelling) != 0;
            };
            const bool requestedSignatureType = wasRequested(member.retType)
                || std::any_of(member.paramTypes.begin(), member.paramTypes.end(), wasRequested);
            if ((unsupportedReturn || unsupportedParameter || incompleteReturn || incompleteParameter)
                && requestedSignatureType)
                member.bindRefusal.clear();
        }

        // Refreshed members register the same deferred wrappers as an imported record.
        EnsureCxxRecordLayoutsForMemberSignatures(reboundRecord, memberName);
        // Re-registration records the siblings that stay refused (private, deleted, unrelated).
        if (auto live = cxxClasses_.find(typeName); lazyNested && live != cxxClasses_.end())
            live->second.refusedMembers.erase(memberName);
        RegisterCxxClassMembers(reboundRecord, fileForLsp, memberName);
        auto updated = cxxClasses_.find(typeName);
        if (updated == cxxClasses_.end()) return false;
        const bool instanceBound = std::find(updated->second.instanceMethodNames.begin(),
                                             updated->second.instanceMethodNames.end(),
                                             memberName)
                                != updated->second.instanceMethodNames.end();
        bool staticBound = false;
        if (!instanceBound)
        {
            auto functions = functionTable.find(typeName + "." + memberName);
            if (functions != functionTable.end())
                for (const auto& function : functions->second)
                    if (function.IsCxx && function.External) { staticBound = true; break; }
        }
        if (!instanceBound && !staticBound)
        {
            /*
             * NOINC2: the one-shot TU mapped the signature but emitted no body (the incremental
             * executor demands it on use); request that body now, as the no-definition retry does.
             */
            const bool bodiless = std::any_of(reboundRecord.members.begin(),
                                              reboundRecord.members.end(), [&](const auto& m) {
                    return m.name == memberName && m.needsLocalDefinition && !m.isDeleted
                        && m.bindRefusal.empty()
                        && (m.kind == cflat_cinterop::RawCxxMember::Instance
                            || m.kind == cflat_cinterop::RawCxxMember::StaticMethod);
                });
            const std::string retryKey = typeName + "." + memberName;
            if (!UseCxxIncrementalRequests() && !lazyNested && bodiless
                && cxxFallbackBodyRetryInFlight_.insert(retryKey).second)
            {
                updated->second.refusedMembers[memberName] = "has no definition cflat can reach: "
                    "clang emitted no body for it (an implicit, defaulted or template member)";
                const bool bodyBound = TryBindRefusedCxxMember(typeName, memberName,
                                                               constructorArgumentCount);
                cxxFallbackBodyRetryInFlight_.erase(retryKey);
                if (bodyBound) return true;
            }
            cxxClasses_[typeName] = previousInfo;
            StoreCxxRecordEntry(typeName, previousRecord);
            return false;
        }

        bool classTypedDefault = false;
        for (const auto& member : reboundRecord.members)
        {
            if (member.name != memberName
                || (member.kind != cflat_cinterop::RawCxxMember::Instance
                    && member.kind != cflat_cinterop::RawCxxMember::StaticMethod))
                continue;
            for (size_t n = 0; n < member.paramTypes.size()
                              && n < member.defaultArgs.size(); ++n)
            {
                if (member.defaultArgs[n].kind != "nonconst"
                    || !HasNonConstDefaultSuffix(member.defaultArgs, n))
                    continue;
                TypeAndValue param;
                if (MapCTypeToTypeAndValue(member.paramTypes[n], param, true)
                    && dataStructures.count(param.TypeName) != 0)
                    classTypedDefault = true;
            }
        }
        bool defaultWrapperBound = false;
        const std::string functionName = instanceBound ? memberName : typeName + "." + memberName;
        if (auto functions = functionTable.find(functionName); functions != functionTable.end())
            for (const auto& function : functions->second)
                if (function.UniqueName.starts_with("__cflat_dflt_")
                    && (!instanceBound || (!function.Parameters.empty()
                        && function.Parameters[0].TypeName == typeName)))
                {
                    defaultWrapperBound = true;
                    break;
                }
        if (classTypedDefault && defaultWrapperBound && verbose)
            std::cout << std::format(
                "[verbose]   C++ member {}.{} default wrapper bound on first use\n",
                typeName, memberName);

        if (!lazyNested) updated->second.refusedMembers.erase(memberName);
        if (instanceBound
            && std::find(updated->second.instanceMethodNames.begin(),
                         updated->second.instanceMethodNames.end(), memberName)
                   == updated->second.instanceMethodNames.end())
            updated->second.instanceMethodNames.push_back(memberName);
        return true;
    }

LLVMBackend::CxxStaticDataValueStatus LLVMBackend::LookupCxxStaticDataValue(
    const std::string& owner, const std::string& member, int64_t& value)
{
        const std::string resolvedOwner = ResolveTypeAlias(owner);
        auto record = cxxRecordEntries_.find(resolvedOwner);
        if (record == cxxRecordEntries_.end()) return CxxStaticDataValueStatus::NotFound;
        auto variable = std::find_if(record->second.staticVars.begin(), record->second.staticVars.end(),
            [&](const auto& candidate) { return candidate.name == member; });
        if (variable == record->second.staticVars.end()) return CxxStaticDataValueStatus::NotFound;
        if (variable->access != cflat_cinterop::AccessPublic)
            return CxxStaticDataValueStatus::Inaccessible;
        if (variable->isFloatConstant)
            return CxxStaticDataValueStatus::NotConstant;
        if (!variable->isCompileTimeConstant)
        {
            std::string ownerSpelling;
            if (!CxxSpellingForCflatType(resolvedOwner, ownerSpelling))
                return CxxStaticDataValueStatus::NotConstant;
            const std::string probeName = "__cflat_static_member_constant_probe." + resolvedOwner
                + "." + member;
            if (!TryGetConstGlobalInt(probeName, value))
            {
                std::string error;
                const std::string spelling = "decltype(" + ownerSpelling + "::" + member + ")";
                if (!RequestCxxTypeInOwningGroup(ownerSpelling, probeName, spelling, {}, error)
                    || !TryGetConstGlobalInt(probeName, value))
                    return CxxStaticDataValueStatus::NotConstant;
            }
            return FoldableStaticValue(*variable, value)
                ? CxxStaticDataValueStatus::IntegerConstant : CxxStaticDataValueStatus::NotConstant;
        }
        value = variable->constantValue;
        return FoldableStaticValue(*variable, value)
            ? CxxStaticDataValueStatus::IntegerConstant : CxxStaticDataValueStatus::NotConstant;
}

bool LLVMBackend::CxxStaticDataIsUnsigned(const std::string& owner, const std::string& member,
                                          std::string* typeName)
{
        const std::string resolvedOwner = ResolveTypeAlias(owner);
        auto record = cxxRecordEntries_.find(resolvedOwner);
        if (record == cxxRecordEntries_.end()) return false;
        auto variable = std::find_if(record->second.staticVars.begin(), record->second.staticVars.end(),
                                     [&](const auto& candidate) { return candidate.name == member; });
        if (variable == record->second.staticVars.end()) return false;
        TypeAndValue tv;
        if (!MapCTypeToTypeAndValue(variable->ctype, tv, /*cxxBoundary*/ true)) return false;
        if (typeName != nullptr && !tv.Pointer) *typeName = tv.TypeName;
        return tv.IsUnsignedInteger() > 0;
}

/*
 * An unsigned 64-bit constant at or above 2^63 has no int64 value: its bits are stored wrapped, so
 * folding it would read it as a negative. It stays a run-time read of the storage (the bits are
 * right there) but is refused wherever a constant is needed, as clang refuses it as an int.
 */
bool LLVMBackend::FoldableStaticValue(const cflat_cinterop::RawCxxStaticVar& variable, int64_t value)
{
        if (value >= 0) return true;
        TypeAndValue tv;
        return !(MapCTypeToTypeAndValue(variable.ctype, tv, /*cxxBoundary*/ true)
                 && tv.IsUnsignedInteger() > 0);
}

/*
 * M6 - make every method a class INHERITS callable on the derived type.
 *
 * A CFlat instance method is resolved by matching the receiver against Parameters[0].TypeName, so
 * a base's method registered with `this` typed as the BASE is invisible on a derived receiver.
 * Rather than teach the member-call path to walk a base graph, each public base's methods are
 * cloned into the derived class's overload set with `this` retyped - same llvm::Function, same
 * clang arrangement, same vtable slot - and the base subobject offset is recorded in
 * cxxThisAdjust_, which the call path adds to `this` right before the call. A non-primary base
 * therefore gets the correct adjusted `this` (Clang's own `getelementptr i8, ptr %obj, N`), and a
 * method the derived class OVERRIDES is left alone: its own registration already won.
 *
 * Records arrive base-before-derived (clang visits them in source order), so a base's own
 * inherited clones are already present when its derived class is processed - which is what makes
 * this work transitively without a second pass.
 */
/*
 * The CFlat identity of a C++ base, which is not always `b.name`.
 * A base that is a class template SPECIALIZATION is referenced by its '$'-mangled identity
 * (torch.nn.Cloneable$torch.nn.LinearImpl) but, unless the specialization was explicitly
 * requested, its own record registered under the bare template name (torch.nn.Cloneable) -
 * clang's qualified name for a specialization decl drops the arguments. Try the canonical-
 * spelling map next, which records the full spelling against whatever identity the record took,
 * and the bare template name last: the spelling map only helps once the specialization's own
 * record has been registered, and records do NOT arrive base-before-derived for a template base.
 * Every specialization shares the one shell anyway.
 */
std::string LLVMBackend::ResolveCxxBaseIdentity(const cflat_cinterop::RawCxxBase& b) const
{
        // A base that IS a class-template specialization must consult the canonical-spelling map
        // FIRST: b.name is the argument-less placeholder every specialization of that template
        // shares, so preferring it would hand back the FIRST specialization's members. Once some
        // request has registered this specialization under its own '$' identity the spelling map
        // names it; otherwise the lookup lands back on the placeholder, as before.
        const bool specializationBase = b.canonicalType.find('<') != std::string::npos;
        if (!specializationBase && cxxClasses_.count(b.name) != 0) return b.name;
        if (!b.canonicalType.empty())
        {
            auto sp = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(b.canonicalType));
            if (sp != cxxForeignTypeSpellings_.end() && cxxClasses_.count(sp->second) != 0)
                return sp->second;
        }
        if (cxxClasses_.count(b.name) != 0) return b.name;
        const size_t sep = b.name.find('$');
        if (sep != std::string::npos && sep > 0 && cxxClasses_.count(b.name.substr(0, sep)) != 0)
            return b.name.substr(0, sep);
        return std::string();
}

std::string LLVMBackend::ResolveCxxBaseRecordName(const cflat_cinterop::RawCxxBase& b) const
{
        // Same fallbacks as ResolveCxxBaseIdentity, against the record table, so a base that is
        // still a pending projection (not yet in cxxClasses_) is found too.
        const bool specializationBase = b.canonicalType.find('<') != std::string::npos;
        if (!specializationBase && cxxRecordEntries_.count(b.name) != 0) return b.name;
        if (!b.canonicalType.empty())
        {
            auto sp = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(b.canonicalType));
            if (sp != cxxForeignTypeSpellings_.end() && cxxRecordEntries_.count(sp->second) != 0)
                return sp->second;
        }
        if (cxxRecordEntries_.count(b.name) != 0) return b.name;
        const size_t sep = b.name.find('$');
        if (sep != std::string::npos && sep > 0 && cxxRecordEntries_.count(b.name.substr(0, sep)) != 0)
            return b.name.substr(0, sep);
        return std::string();
}

std::string LLVMBackend::ResolveCxxBaseIdentity(const CxxClassInfo::BaseRef& b) const
{
        cflat_cinterop::RawCxxBase raw;
        raw.name = b.name;
        raw.canonicalType = b.canonicalType;
        return ResolveCxxBaseIdentity(raw);
}

static std::string CxxBaseMethodSignatureKey(
    const LLVMBackend::CxxClassInfo::Method& method)
{
        std::string key = method.raw.name + (method.raw.isConst ? "|const" : "|mut")
            + "|thisrq=" + std::to_string(method.raw.refQualifier);
        for (size_t i = 1; i < method.raw.paramTypes.size(); ++i)
            key += "|" + method.raw.paramTypes[i];
        return key;
}

std::vector<LLVMBackend::CxxClassInfo::Method> LLVMBackend::FindCxxBaseMethods(
    const std::string& baseType, const std::string& methodName) const
{
        std::vector<CxxClassInfo::Method> result;
        std::unordered_set<std::string> visited;
        std::unordered_set<std::string> methodsSeen;
        std::function<void(const std::string&)> visit = [&](const std::string& typeName) {
            if (!visited.insert(typeName).second) return;
            auto it = cxxClasses_.find(typeName);
            if (it == cxxClasses_.end()) return;
            for (const auto& method : it->second.directMethods)
                if (method.raw.kind == cflat_cinterop::RawCxxMember::Instance
                    && method.raw.name == methodName
                    && methodsSeen.insert(CxxBaseMethodSignatureKey(method)).second)
                    result.push_back(method);
            for (const auto& base : it->second.bases)
            {
                const std::string identity = ResolveCxxBaseIdentity(base);
                if (!identity.empty()) visit(identity);
            }
        };
        visit(baseType);
        return result;
}

std::vector<LLVMBackend::CxxClassInfo::Method> LLVMBackend::FindCxxBaseVirtualMethods(
    const std::string& baseType) const
{
        std::vector<CxxClassInfo::Method> result;
        std::unordered_set<std::string> visited;
        std::unordered_set<std::string> methodsSeen;
        std::function<void(const std::string&)> visit = [&](const std::string& typeName) {
            if (!visited.insert(typeName).second) return;
            auto it = cxxClasses_.find(typeName);
            if (it == cxxClasses_.end()) return;
            for (const auto& method : it->second.directMethods)
                if (method.raw.isVirtual
                    && methodsSeen.insert(CxxBaseMethodSignatureKey(method)).second)
                    result.push_back(method);
            for (const auto& base : it->second.bases)
            {
                const std::string identity = ResolveCxxBaseIdentity(base);
                if (!identity.empty()) visit(identity);
            }
        };
        visit(baseType);
        return result;
}

bool LLVMBackend::CxxBaseHasAccessibleMoveOrCopy(const std::string& baseType) const
{
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(baseType, "__ctor");
        const auto* info = GetCxxClassInfo(baseType);
        if (info == nullptr) return false;
        for (const auto& ctor : info->constructors)
            if ((ctor.isMoveCtor || ctor.isCopyCtor) && !ctor.isDeleted
                && ctor.access != cflat_cinterop::AccessPrivate)
                return true;
        return info->hasCopyCtor && !info->hasDeletedCopyCtor;
}

/*
 * A by-value C++ class parameter of a [cpp] override is borrowed (an alias in the CFlat body)
 * only when the wrapper can neither bind the twin's own parameter nor forward a copy into the
 * body. A caller-destroyed parameter is always bound in place (the body's by-value ABI is a
 * pointer to caller-owned storage); only a callee-destroyed one (MS ABI, trivial_abi) forwards.
 */
bool LLVMBackend::CxxClassOverrideParamIsBorrowed(const std::string& typeName) const
{
        if (!CxxOverrideParamForwardsByValue(typeName)) return false;
        const_cast<LLVMBackend*>(this)->EnsureCxxMemberProjected(typeName, "__ctor");
        const auto* info = GetCxxClassInfo(typeName);
        if (info == nullptr) return false;

        bool canTransfer = false;
        for (const auto& ctor : info->constructors)
        {
            if (!ctor.isCopyCtor && !ctor.isMoveCtor) continue;
            if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic) continue;
            // The generated wrapper can forward through T&& or const T&, but not T&.
            if (ctor.isMoveCtor
                || (ctor.isCopyCtor && ctor.params.size() == 2
                    && ctor.params[1].CxxConstRef()))
                canTransfer = true;
        }
        return !canTransfer;
}

void LLVMBackend::RecordCppStructBase(const std::string& structName,
                                      const std::string& baseName)
{
        if (!structName.empty() && !baseName.empty()) cppStructBases_[structName] = baseName;
}

void LLVMBackend::RegisterCppStructName(const std::string& structName)
{
        if (!structName.empty()) cppStructNames_.insert(structName);
}

void LLVMBackend::RegisterCFlatStructName(const std::string& structName)
{
        if (!structName.empty()) cflatStructNames_.insert(structName);
}

bool LLVMBackend::IsCFlatStructName(const std::string& structName) const
{
        return cflatStructNames_.count(structName) != 0;
}

bool LLVMBackend::CRecordLayoutMatches(const CRecordLayoutDef& def, const CRecordEntry& r)
{
        if (def.sizeBytes != r.sizeBytes || def.alignBytes != r.alignBytes || def.isUnion != r.isUnion
            || def.isPacked != r.isPacked || def.fields.size() != r.fields.size())
            return false;
        for (size_t i = 0; i < def.fields.size(); ++i)
        {
            const CRecordFieldEntry& a = def.fields[i];
            const CRecordFieldEntry& b = r.fields[i];
            if (a.name != b.name || a.ctype != b.ctype || a.offsetBytes != b.offsetBytes
                || a.sizeBytes != b.sizeBytes || a.bitOffset != b.bitOffset || a.bitWidth != b.bitWidth
                || a.isBitfield != b.isBitfield || a.inherited != b.inherited)
                return false;
        }
        return true;
}

bool LLVMBackend::IsCppStructName(const std::string& structName) const
{
        return cppStructNames_.count(structName) != 0;
}

/*
 * Clang spells the generated record of a [cpp] struct `__cflat_user::<encoded>`, so a bare C++
 * record name equal to a [cpp] struct name is always a same-named import (`::GlobalSelf`). It gets
 * its own CFlat key, and the [cpp] struct keeps the bare name, as two C++ classes coexist.
 */
std::string LLVMBackend::CxxImportCollisionKey(const std::string& name) const
{
        if (cppStructNames_.empty() || !IsCppStructName(name)) return {};
        return std::string(cflat_cinterop::kCxxImportCollisionPrefix) + name;
}

std::string LLVMBackend::CxxRegisteredRecordName(const CRecordEntry& r) const
{
        if (!r.isCxx || r.canonicalCtype.find("__cflat_user::") != std::string::npos) return r.name;
        return CxxImportCollisionIdentity(r.name);
}

// Only for an identity derived from a clang spelling with no generated record in it.
std::string LLVMBackend::CxxImportCollisionIdentity(const std::string& identity) const
{
        if (cppStructNames_.empty() || identity.find("__cflat_user.") != std::string::npos)
            return identity;
        std::string out = identity;
        for (size_t pos = 0; pos <= out.size(); )
        {
            size_t end = pos;
            while (end < out.size() && (std::isalnum((unsigned char)out[end])
                                        || out[end] == '_' || out[end] == '.'))
                ++end;
            const std::string key = CxxImportCollisionKey(out.substr(pos, end - pos));
            if (!key.empty() && (pos == 0 || out[pos - 1] == '$'))
            {
                out.replace(pos, end - pos, key);
                end = pos + key.size();
            }
            pos = end + 1;
        }
        return out;
}

/*
 * A C++ identity naming a [cpp] struct as a template argument spells it as clang sees it
 * (`std.weak_ptr$__cflat_user.<encoded ns.Self>`). Publish it under the CFlat spelling the program
 * writes (`std.weak_ptr$ns.Self`) so both name ONE registration. The struct's own record
 * (`__cflat_user.Self`, no '$' before it) is left alone.
 */
std::string LLVMBackend::CanonicalCxxForeignIdentity(const std::string& spelling,
                                                     bool clangSpelling) const
{
        const std::string identity = cflat_cinterop::CxxForeignIdentity(spelling);
        return CanonicalGeneratedCxxIdentity(clangSpelling ? CxxImportCollisionIdentity(identity)
                                                           : identity);
}

std::string LLVMBackend::CanonicalGeneratedCxxIdentity(const std::string& identity) const
{
        static const std::string user = "__cflat_user.";
        if (cppStructNames_.empty() || identity.find(user) == std::string::npos) return identity;
        std::string out = identity;
        for (size_t pos = 0; (pos = out.find(user, pos)) != std::string::npos; )
        {
            const size_t start = pos + user.size();
            size_t end = start;
            while (end < out.size()
                   && (std::isalnum((unsigned char)out[end]) || out[end] == '_'))
                ++end;
            const std::string token = out.substr(start, end - start);
            // The encoding is injective: decode once, then require a registered [cpp] struct.
            std::string decoded;
            const bool known = cflat_cinterop::DecodeGeneratedCflatStructIdentifier(token, decoded)
                && IsCppStructName(decoded);
            if (!known || pos == 0 || out[pos - 1] != '$')
            {
                pos = end;
                continue;
            }
            out.replace(pos, end - pos, decoded);
            pos += decoded.size();
        }
        return out;
}

void LLVMBackend::RegisterCppStructProtectedBaseMembers(const std::string& structName)
{
        std::string baseName;
        if (!GetCppStructBase(structName, baseName)) return;

        std::unordered_set<std::string> visited;
        std::function<void(const std::string&)> visit = [&](const std::string& typeName) {
            if (!visited.insert(typeName).second) return;
            auto infoIt = cxxClasses_.find(typeName);
            auto recordIt = cxxRecordEntries_.find(typeName);
            if (infoIt == cxxClasses_.end() || recordIt == cxxRecordEntries_.end()) return;
            for (const auto& base : infoIt->second.bases)
            {
                const std::string identity = ResolveCxxBaseIdentity(base);
                if (!identity.empty()) visit(identity);
            }
            for (const auto& member : Pin(recordIt->second.members))
            {
                if (member.kind != cflat_cinterop::RawCxxMember::Instance
                    || member.access != cflat_cinterop::AccessProtected)
                    continue;
                RegisterCxxClassMembers(recordIt->second, member.file.empty()
                    ? std::string() : member.file, member.name);
            }
            if (auto refreshed = cxxRecordEntries_.find(typeName);
                refreshed != cxxRecordEntries_.end())
                RegisterCxxInheritedMembers(refreshed->second);
        };
        visit(baseName);

        auto derived = cxxRecordEntries_.find(structName);
        if (derived == cxxRecordEntries_.end()) return;
        for (int round = 0; round < 8; ++round)
            if (!RegisterCxxInheritedMembers(derived->second)) break;
    }

bool LLVMBackend::GetCppStructBase(const std::string& structName, std::string& baseName) const
{
        auto it = cppStructBases_.find(structName);
        if (it == cppStructBases_.end()) return false;
        baseName = it->second;
        return true;
}

bool LLVMBackend::GetCxxTypeOwnerGroup(const std::string& typeName, size_t& group) const
{
        auto it = cxxTypeOwnerGroup_.find(typeName);
        if (it == cxxTypeOwnerGroup_.end()) return false;
        group = it->second;
        return true;
}

bool LLVMBackend::IsCxxConstructingStructor(const std::string& typeName,
                                            const CxxClassInfo::Structor& st)
{
        // Every structor EmitCxxStructorCall sees constructs, except the destructor and the
        // assignment operators (the object already exists).
        const CxxClassInfo* info = GetCxxClassInfo(ResolveTypeAlias(typeName));
        if (info == nullptr) return true;
        const std::string& name = st.linkageName;
        if (name == info->destructor.linkageName || name == info->copyAssign.linkageName
            || name == info->moveAssign.linkageName)
            return false;
        for (const auto* list : { &info->copyAssignOverloads, &info->moveAssignOverloads })
            for (const CxxClassInfo::Structor& op : *list)
                if (op.linkageName == name) return false;
        for (const auto& [key, transfer] : info->xvalueTransfers)
            if (key.starts_with("assign") && transfer.linkageName == name) return false;
        return true;
}

std::string LLVMBackend::ValidateCxxVTableDeleteDemand(const std::string& typeName)
{
        // The verdict was computed at extraction and cached with the record, so a warm compile
        // refuses here exactly like a cold one, with no live group and no clang request.
        const std::string resolvedType = ResolveTypeAlias(typeName);
        if (!CxxHasVirtualDestructor(resolvedType)) return {};
        const CxxClassInfo* info = GetCxxClassInfo(resolvedType);
        if (info == nullptr || info->vtableDeleteVerdict.empty()) return {};
        return "clang: " + info->vtableDeleteVerdict;
}

static std::string CppStructOverrideNameKey(const std::string& structName,
                                            const std::string& methodName,
                                            const std::vector<LLVMBackend::TypeAndValue>& params)
{
        std::string key = structName + "#" + methodName + "#";
        for (const auto& param : params)
            key += param.TypeName + ":" + std::to_string(param.Pointer) + ":"
                + std::to_string(param.ValuePointerDepth()) + ":"
                + std::to_string(param.IsRvalueRef) + ";";
        return key;
}

void LLVMBackend::RegisterCppStructOverrideName(
    const std::string& structName, const std::string& methodName,
    const std::vector<TypeAndValue>& params, const std::string& stableName)
{
        cppStructOverrideNames_[CppStructOverrideNameKey(structName, methodName, params)] = stableName;
}

bool LLVMBackend::GetCppStructOverrideName(
    const std::string& structName, const std::string& methodName,
    const std::vector<TypeAndValue>& params, std::string& stableName) const
{
        auto it = cppStructOverrideNames_.find(
            CppStructOverrideNameKey(structName, methodName, params));
        if (it == cppStructOverrideNames_.end()) return false;
        stableName = it->second;
        return true;
}

static bool SameCppMappedType(const LLVMBackend::TypeAndValue& left,
                              const LLVMBackend::TypeAndValue& right)
{
        return left.TypeName == right.TypeName
            && left.Pointer == right.Pointer
            && left.ValuePointerDepth() == right.ValuePointerDepth()
            && left.IsArrayView == right.IsArrayView
            && left.IsRvalueRef == right.IsRvalueRef;
}

/*
 * The `<stable>_nd` entry runs the override body with its forwarded by-value C++ parameters left
 * alive: the twin passes them by reference and C++ destroys them once. The clone is the body
 * minus the calls of each parameter's own registered destructor on that parameter (`targets`:
 * argument index -> destructor); a copy or local made from it keeps its destroy. nullptr when a
 * parameter with a destructor has no such call to drop (the clone would destroy it twice).
 */
static llvm::Function* CloneOverrideBodyKeepingParams(
    llvm::Function* body, const std::vector<std::pair<unsigned, llvm::Function*>>& targets)
{
    llvm::ValueToValueMapTy valueMap;
    llvm::Function* clone = llvm::CloneFunction(body, valueMap);  // already in the module
    clone->setName("nd_" + body->getName().str());
    clone->setLinkage(llvm::GlobalValue::InternalLinkage);
    for (const auto& [index, destructor] : targets)
    {
        llvm::Value* keep = clone->getArg(index);
        std::vector<llvm::CallBase*> dead;
        for (auto& block : *clone)
            for (auto& inst : block)
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&inst))
                    if (call->getCalledFunction() == destructor && call->arg_size() == 1
                        && call->getArgOperand(0) == keep)
                        dead.push_back(call);
        if (dead.empty())
        {
            clone->eraseFromParent();
            return nullptr;
        }
        for (auto* call : dead)
        {
            if (!call->use_empty()) call->replaceAllUsesWith(keep);
            // An invoked destroy (EH-protected scope) becomes a plain branch to its normal edge.
            if (auto* invoke = llvm::dyn_cast<llvm::InvokeInst>(call))
            {
                invoke->getUnwindDest()->removePredecessor(invoke->getParent());
                llvm::BranchInst::Create(invoke->getNormalDest(), invoke->getIterator());
            }
            call->eraseFromParent();
        }
    }
    return clone;
}

bool LLVMBackend::CxxOverrideParamUsesNonDestroyingEntry(const TypeAndValue& param) const
{
    if (param.Pointer || param.PointerDepth != 0 || param.IsArrayView || param.IsAlias
        || param.IsRvalueRef || param.CxxConstRef() || param.IsCxxRefToPointer)
        return false;
    return CxxOverrideParamForwardsByValue(param.TypeName)
        && !CxxClassOverrideParamIsBorrowed(param.TypeName);
}

bool LLVMBackend::CxxCtorParamPassedByAddress(const TypeAndValue& param) const
{
    // A class the C++ ABI passes by address, or a trivial one the forwarding could not copy.
    if (param.Pointer || param.PointerDepth != 0 || param.IsArrayView || param.IsAlias
        || param.IsRvalueRef || param.IsInterface || param.IsCxxRefToPointer)
        return false;
    const CxxClassInfo* info = GetCxxClassInfo(param.TypeName);
    return IsForeignNontrivialCxxClass(param.TypeName) || HasForeignNontrivialCxxField(param.TypeName)
        || (info != nullptr && (info->hasDeletedCopyCtor || !info->hasCopyCtor));
}

bool LLVMBackend::CxxOverrideHasNonDestroyingEntry(const std::vector<TypeAndValue>& params) const
{
    return std::any_of(params.begin(), params.end(),
                       [&](const TypeAndValue& param) {
                           return CxxOverrideParamUsesNonDestroyingEntry(param);
                       });
}

llvm::Function* LLVMBackend::EmitCppStructOverrideThunk(
    llvm::Function* original, const std::string& structName,
    const std::string& methodName, const std::vector<TypeAndValue>& params,
    bool nonDestroyingEntry)
{
        if (original == nullptr) return nullptr;
        std::string baseName;
        std::string stableName;
        if (!GetCppStructBase(structName, baseName))
            baseName.clear();
        if (!GetCppStructOverrideName(structName, methodName, params, stableName))
            return nullptr;
        if (nonDestroyingEntry)
        {
            std::vector<std::pair<unsigned, llvm::Function*>> targets;
            // The user parameters (each plus its raw-array count, if any) end the body's list.
            size_t slots = 0;
            for (const auto& param : params) slots += ParameterCarriesRawArrayCount(param) ? 2 : 1;
            if (slots > original->arg_size()) return nullptr;
            size_t index = original->arg_size() - slots;
            for (size_t i = 0; i < params.size();
                 index += ParameterCarriesRawArrayCount(params[i]) ? 2 : 1, ++i)
            {
                if (!CxxOverrideParamUsesNonDestroyingEntry(params[i])) continue;
                // A trivially destructible class has no destroy for the body to drop.
                if (auto* destructor = GetOrCreateCxxClassDestructor(params[i].TypeName))
                    targets.emplace_back(static_cast<unsigned>(index), destructor);
            }
            original = CloneOverrideBodyKeepingParams(original, targets);
            if (original == nullptr) return nullptr;
            stableName += "_nd";
        }
        if (stableName.starts_with("__cflat_mth_"))
        {
            const CSigEntry* helperSig = nullptr;
            for (const auto& [name, signatures] : cxxFunctionSignatures_)
            {
                (void)name;
                auto found = std::find_if(signatures.begin(), signatures.end(),
                    [&](const CSigEntry& sig) {
                        return (sig.linkageName == stableName || sig.name == stableName)
                            && sig.abi.valid && sig.params.size() == params.size() + 1;
                    });
                if (found != signatures.end()) { helperSig = &*found; break; }
            }
            if (helperSig == nullptr) return nullptr;
            CxxFunctionPointerAbiPlan plan;
            plan.ret = helperSig->ret;
            plan.params = helperSig->params;
            plan.params[0].TypeName = structName;
            plan.params[0].Pointer = true;
            std::string mismatch;
            CxxAbiPlanScope abiScope(*this, &helperSig->abi, &mismatch);
            if (!BuildAbiRecipeFromClangPlan(methodName, helperSig->abi,
                                             plan.ret, plan.params, plan.recipe))
            {
                LogErrorMessage("C++ method '{}.{}' has an unsupported ABI: {}",
                                { structName, methodName,
                                  mismatch.empty() ? "unknown ABI mismatch" : mismatch });
                return nullptr;
            }
            return GetOrCreateReverseAbiFunctionThunk(original, plan, stableName, true);
        }
        if (baseName.empty()) return nullptr;
        for (const auto& candidate : FindCxxBaseMethods(baseName, methodName))
        {
            if (candidate.raw.abi.valid)
            {
                if (candidate.params.size() != params.size() + 1) continue;
                bool same = true;
                for (size_t i = 0; i < params.size(); ++i)
                    if (!SameCppMappedType(candidate.params[i + 1], params[i])) same = false;
                if (!same) continue;
                CxxFunctionPointerAbiPlan plan;
                plan.ret = candidate.ret;
                plan.params = candidate.params;
                plan.params[0].TypeName = structName;
                plan.params[0].Pointer = true;
                std::string mismatch;
                const cflat_cinterop::RawAbi* helperAbiPlan = nullptr;
                AbiRecipe fallbackHelperRecipe;
                const FunctionSymbol* helperSymbol = nullptr;
                if (auto* helperFunction = module->getFunction(stableName))
                    if ((helperSymbol = GetFunctionSymbol(helperFunction)) != nullptr
                        && helperSymbol->CxxAbi.valid)
                    {
                        helperAbiPlan = &helperSymbol->CxxAbi;
                        plan.ret = helperSymbol->ReturnType;
                        plan.params = helperSymbol->Parameters;
                        if (!plan.params.empty())
                        {
                            plan.params[0].TypeName = structName;
                            plan.params[0].Pointer = true;
                        }
                    }
                const CSigEntry* helperSig = nullptr;
                for (const auto& [name, signatures] : cxxFunctionSignatures_)
                {
                    if (helperAbiPlan != nullptr) break;
                    (void)name;
                    auto found = std::find_if(signatures.begin(), signatures.end(),
                        [&](const CSigEntry& sig) {
                            return (sig.linkageName == stableName || sig.name == stableName)
                                && sig.abi.valid
                                && sig.params.size() == plan.params.size();
                        });
                    if (found != signatures.end()) { helperSig = &*found; break; }
                }
                if (helperAbiPlan == nullptr)
                {
                    if (helperSig != nullptr)
                    {
                        helperAbiPlan = &helperSig->abi;
                        plan.ret = helperSig->ret;
                        plan.params = helperSig->params;
                        if (!plan.params.empty())
                        {
                            plan.params[0].TypeName = structName;
                            plan.params[0].Pointer = true;
                        }
                    }
                    else
                    {
                        // The thunk calls a free C helper: classify its actual signature,
                        // including Self*, instead of borrowing the base member arrangement.
                        fallbackHelperRecipe = ComputeAbiRecipe(plan.ret, plan.params);
                        AbiRecipe cxxValueRecipe = ComputeCxxReturnAbiRecipe(plan.ret, plan.params);
                        if (cxxValueRecipe.retSlot.kind == AbiSlot::SRetReturn)
                            fallbackHelperRecipe.retSlot = cxxValueRecipe.retSlot;
                        for (size_t i = 0; i < fallbackHelperRecipe.paramSlots.size()
                             && i < cxxValueRecipe.paramSlots.size(); ++i)
                            if (cxxValueRecipe.paramSlots[i].kind == AbiSlot::ByVal)
                                fallbackHelperRecipe.paramSlots[i] = cxxValueRecipe.paramSlots[i];
                    }
                }
                bool builtRecipe = false;
                if (helperAbiPlan != nullptr)
                {
                    CxxAbiPlanScope abiScope(*this, helperAbiPlan, &mismatch);
                    builtRecipe = BuildAbiRecipeFromClangPlan(methodName, *helperAbiPlan,
                                                               plan.ret, plan.params,
                                                               plan.recipe);
                }
                else
                {
                    plan.recipe = std::move(fallbackHelperRecipe);
                    builtRecipe = true;
                }
                if (!builtRecipe)
                {
                    LogErrorMessage("override method '{}.{}' has an unsupported C++ ABI: {}",
                                    { structName, methodName,
                                      mismatch.empty() ? "unknown ABI mismatch" : mismatch });
                    return nullptr;
                }
                return GetOrCreateReverseAbiFunctionThunk(original, plan, stableName, true);
            }
        }
        return nullptr;
}

/*
 * A method a class INHERITS is cloned into the derived overload set only when the base bound it.
 * A base member that was REFUSED is therefore invisible from the derived class - the refusal
 * lives on the base, so the derived class's refusedMembers says nothing and the ordinary retry
 * above never runs. Rebind on the base (recursively, for a deeper hierarchy) and re-run the
 * inheritance clone so the newly bound overload reaches the derived receiver.
 */
/*
 * A base that is a class-template SPECIALIZATION (`NormBase<1, Norm1>`, `BatchNormImplBase<1,
 * BatchNorm1dImpl>`) arrives from the header walk under the argument-less placeholder every
 * specialization of that template shares, whose members are the FIRST specialization's - and an
 * inline member of a class template has no body in the header TU at all until some request
 * ODR-uses it for concrete arguments. The derived record's base entry carries the full canonical
 * spelling, so request THAT specialization under its own '$' identity with definitions. When the
 * placeholder already stands for exactly these arguments RequestCxxForeignType aliases the new
 * identity onto it and rebinds the refused members there, which is equally correct.
 */
void LLVMBackend::RequestCxxSpecializationBase(const std::string& derivedName,
                                               const cflat_cinterop::RawCxxBase& b)
{
        if (b.canonicalType.find('<') == std::string::npos) return;
        const std::string spelling = CxxMemberValueSpelling(b.canonicalType);
        if (spelling.empty()) return;
        const std::string identity = CanonicalCxxForeignIdentity(spelling);
        if (identity.empty() || identity == derivedName) return;
        if (cxxClasses_.count(identity) != 0 || cxxForeignRequests_.count(identity) != 0) return;
        auto ownerIt = cxxTypeOwnerGroup_.find(derivedName);
        if (ownerIt == cxxTypeOwnerGroup_.end()) return;
        CxxRequestGroup group = MakeCxxClassRequestGroup(ownerIt->second, derivedName);
        if (group.headers.empty()) return;
        CxxRequestGroupScope groupScope(*this, &group);
        std::string error;
        RequestCxxForeignType(identity, spelling, error, /*needDefinitions*/ true,
                              /*explicitInstantiation*/ true);
}

bool LLVMBackend::TryBindRefusedCxxBaseMember(const std::string& typeName,
                                              const std::string& memberName)
{
        auto recordIt = cxxRecordEntries_.find(typeName);
        if (recordIt == cxxRecordEntries_.end() || recordIt->second.bases.empty()) return false;
        const std::string guardKey = typeName + "." + memberName;
        if (!cxxInheritedRebindInFlight_.insert(guardKey).second) return false;
        // Bound as an instance method, or as a static reached through the class name.
        auto hasBoundMember = [&](const std::string& owner) {
            auto info = cxxClasses_.find(owner);
            if (info == cxxClasses_.end()) return false;
            if (std::find(info->second.instanceMethodNames.begin(),
                          info->second.instanceMethodNames.end(), memberName)
                != info->second.instanceMethodNames.end())
                return true;
            auto functions = functionTable.find(owner + "." + memberName);
            return functions != functionTable.end()
                && std::any_of(functions->second.begin(), functions->second.end(),
                               [](const FunctionSymbol& f) { return f.IsCxx && !f.IsMethod; });
        };
        bool bound = false;
        for (const auto& b : recordIt->second.bases)
        {
            if (b.access != cflat_cinterop::AccessPublic) continue;
            RequestCxxSpecializationBase(typeName, b);
            const std::string baseName = ResolveCxxBaseIdentity(b);
            if (baseName.empty() || baseName == typeName) continue;
            if (TryBindRefusedCxxMember(baseName, memberName)) bound = true;
            // The specialization request above may have bound the member on the base already
            // (the alias path rebinds refused members and clears the refusal), in which case the
            // retry has nothing left to do but the derived class still needs the clone.
            else if (hasBoundMember(baseName))
                bound = true;
        }
        cxxInheritedRebindInFlight_.erase(guardKey);
        if (!bound) return false;
        RegisterCxxInheritedMembers(cxxRecordEntries_.find(typeName)->second);
        return hasBoundMember(typeName);
}

bool LLVMBackend::RegisterCxxInheritedMembers(const CRecordEntry& r)
{
        if (!r.isCxx || !r.layoutRefusal.empty() || r.bases.empty()) return false;
        auto self = cxxClasses_.find(r.name);
        if (self == cxxClasses_.end()) return false;
        bool added = false;

        // Signature key of one overload, ignoring `this` - two members with the same key are the
        // same method, so the most derived declaration wins.
        auto sigKey = [](const std::string& name, const std::vector<TypeAndValue>& params,
                         int refQualifier) {
            std::string k = name;
            k += "|thisrq=" + std::to_string(refQualifier);
            for (size_t i = 1; i < params.size(); ++i)
                k += "|" + params[i].TypeName + (params[i].Pointer ? "*" : "");
            return k;
        };
        auto rawOverloadKey = [](const cflat_cinterop::RawCxxMember& method) {
            std::string k = method.name + (method.isConst ? "|const" : "|mut")
                + (method.isVolatile ? "|volatile" : "")
                + "|rq=" + std::to_string(method.refQualifier)
                + (method.variadic ? "|va" : "");
            for (size_t i = 1; i < method.paramTypes.size(); ++i)
                k += "|" + method.paramTypes[i];
            return k;
        };

        // Records the name on the derived class's member list. A base member that is ALREADY in
        // the overload set (cloned by an earlier record that shares this CFlat identity) still
        // has to be listed here: RegisterCxxClassMembers rebuilds CxxClassInfo from scratch for
        // every record, so a shell shared by several template specializations loses the list on
        // each new specialization while functionTable keeps the symbols.
        std::set<std::string> listed(self->second.instanceMethodNames.begin(),
                                     self->second.instanceMethodNames.end());
        auto noteMethodName = [&](const std::string& mn, int access = cflat_cinterop::AccessPublic) {
            if (!listed.insert(mn).second) return;
            self->second.instanceMethodNames.push_back(mn);
            auto it = self->second.memberAccess.find(mn);
            if (it == self->second.memberAccess.end() || access < it->second)
                self->second.memberAccess[mn] = access;
        };

        // [class.member.lookup]: a name this class declares hides every base member of that name;
        // a using-declaration lists the base overloads among the class's own members.
        std::set<std::string> declaredNames(r.declaredMemberNames.begin(),
                                            r.declaredMemberNames.end());
        // name -> base linkage -> access of the using-declaration naming it. A using-declaration
        // brings in only the base overloads it names; other overloads of that name stay hidden.
        std::map<std::string, std::map<std::string, int>> usingShadows;
        // Fall back to a matching base declaration when this class's virtual slot is unnameable.
        std::set<std::string> refusedVirtualSlotNames;
        for (const auto& m : r.members)
            if ((m.kind == cflat_cinterop::RawCxxMember::Instance
                 || m.kind == cflat_cinterop::RawCxxMember::StaticMethod)
                && !m.isConversion && !m.isImplicit)
            {
                if (m.isUsingShadow) usingShadows[m.name][m.linkageName] = m.access;
                else declaredNames.insert(m.name);
            }
        for (const auto& [mn, refusal] : self->second.refusedMembers)
            if (refusal == "is virtual but cflat could not determine its vtable slot")
                refusedVirtualSlotNames.insert(mn);
        // A base overload of a using-declared name is admitted only when a using-declaration of
        // this class names it at public access. A non-public one is refused by its own member.
        auto usingAdmits = [&](const std::string& mn, const std::string& linkage) {
            auto names = usingShadows.find(mn);
            if (names == usingShadows.end()) return false;
            auto shadow = names->second.find(linkage);
            return shadow != names->second.end()
                && shadow->second == cflat_cinterop::AccessPublic;
        };

        std::set<std::string> present;
        for (const std::string& mn : self->second.instanceMethodNames)
        {
            auto fit = functionTable.find(mn);
            if (fit == functionTable.end()) continue;
            for (const FunctionSymbol& sym : fit->second)
                if (sym.IsMethod && !sym.Parameters.empty() && sym.Parameters[0].TypeName == r.name)
                    present.insert(sigKey(mn, sym.Parameters, sym.CxxRefQualifier));
        }

        for (const auto& b : r.bases)
        {
            if (b.access != cflat_cinterop::AccessPublic) continue;
            const std::string baseName = ResolveCxxBaseIdentity(b);
            if (baseName.empty() || baseName == r.name) continue;
            auto bit = cxxClasses_.find(baseName);
            if (bit == cxxClasses_.end() || bit == self) continue;
            const std::vector<std::string> baseStaticNames = bit->second.staticMethodNames;
            for (const std::string& mn : baseStaticNames)
            {
                const bool usingNamed = usingShadows.count(mn) != 0;
                if (declaredNames.count(mn) != 0 && !usingNamed) continue;
                auto accessIt = bit->second.memberAccess.find(mn);
                const int access = accessIt == bit->second.memberAccess.end()
                    ? cflat_cinterop::AccessPublic : accessIt->second;
                if (access != cflat_cinterop::AccessPublic)
                {
                    auto currentAccess = self->second.memberAccess.find(mn);
                    if (currentAccess == self->second.memberAccess.end()
                        || access < currentAccess->second)
                        self->second.memberAccess[mn] = access;
                    self->second.refusedMembers[mn] = access == cflat_cinterop::AccessPrivate
                        ? "is private" : "is protected";
                    continue;
                }
                auto fit = functionTable.find(baseName + "." + mn);
                if (fit == functionTable.end()) continue;
                // No admitted overload: create no entry, so the direct member's refusal still speaks.
                if (usingNamed && std::none_of(fit->second.begin(), fit->second.end(),
                        [&](const FunctionSymbol& baseSym) {
                            return !baseSym.IsMethod && baseSym.IsCxx
                                && usingAdmits(mn, baseSym.UniqueName);
                        }))
                    continue;
                const std::string inheritedName = r.name + "." + mn;
                auto& target = functionTable[inheritedName];
                for (const FunctionSymbol& baseSym : fit->second)
                {
                    if (baseSym.IsMethod || !baseSym.IsCxx) continue;
                    if (usingNamed && !usingAdmits(mn, baseSym.UniqueName)) continue;
                    auto existing = std::find_if(target.begin(), target.end(),
                        [&](const FunctionSymbol& sym) {
                            return sym.UniqueName == baseSym.UniqueName;
                        });
                    if (existing != target.end()) continue;
                    FunctionSymbol inheritedSym = baseSym;
                    target.push_back(std::move(inheritedSym));
                    RecordLastFunctionSymbol(inheritedName);
                    added = true;
                }
                if (!target.empty())
                {
                    if (std::find(self->second.staticMethodNames.begin(),
                                  self->second.staticMethodNames.end(), mn)
                        == self->second.staticMethodNames.end())
                        self->second.staticMethodNames.push_back(mn);
                    self->second.memberAccess[mn] = cflat_cinterop::AccessPublic;
                }
            }
            // Snapshot: the clone loop appends to self->second.instanceMethodNames, and the
            // base's list is the same vector when two specializations collapse onto one shell.
            const std::vector<std::string> baseMethodNames = bit->second.instanceMethodNames;
            for (const std::string& mn : baseMethodNames)
            {
                auto fit = functionTable.find(mn);
                if (fit == functionTable.end()) continue;
                // Snapshot: the loop below appends to this same overload vector.
                std::vector<FunctionSymbol> fromBase;
                for (const FunctionSymbol& sym : fit->second)
                {
                    if (!sym.IsMethod || sym.Parameters.empty()) continue;
                    // Re-seed the dedup set from the overload set itself: a specialization that
                    // collapsed onto an already-populated shell arrives with a FRESH CxxClassInfo,
                    // so instanceMethodNames no longer lists clones a sibling already made. Without
                    // this the same base method is cloned once per specialization.
                    if (sym.Parameters[0].TypeName == r.name)
                    {
                        present.insert(sigKey(mn, sym.Parameters, sym.CxxRefQualifier));
                        noteMethodName(mn);
                    }
                    if (sym.IsCxx && sym.Parameters[0].TypeName == baseName
                        && (usingShadows.count(mn) != 0
                                ? usingAdmits(mn, sym.UniqueName)
                                : (declaredNames.count(mn) == 0
                                   || refusedVirtualSlotNames.count(mn) != 0)))
                        fromBase.push_back(sym);
                }
                for (FunctionSymbol sym : fromBase)
                {
                    const std::string key = sigKey(mn, sym.Parameters, sym.CxxRefQualifier);
                    bool conflictingInheritedOperator = false;
                    if (mn.starts_with("operator"))
                    {
                        const auto candidates = functionTable.find(mn);
                        if (candidates != functionTable.end())
                        {
                            const bool alreadyCloned = std::any_of(
                                candidates->second.begin(), candidates->second.end(),
                                [&](const FunctionSymbol& candidate) {
                                    return candidate.IsCxx && candidate.IsMethod
                                        && !candidate.Parameters.empty()
                                        && candidate.Parameters[0].TypeName == r.name
                                        && candidate.UniqueName == sym.UniqueName;
                                });
                            if (alreadyCloned) continue;
                            conflictingInheritedOperator = present.count(key) != 0
                                && std::any_of(candidates->second.begin(), candidates->second.end(),
                                    [&](const FunctionSymbol& candidate) {
                                        return candidate.IsCxx && candidate.IsMethod
                                            && !candidate.Parameters.empty()
                                            && candidate.Parameters[0].TypeName == r.name
                                            && sigKey(mn, candidate.Parameters,
                                                      candidate.CxxRefQualifier) == key
                                            && candidate.UniqueName != sym.UniqueName;
                                    });
                            if (conflictingInheritedOperator)
                            {
                                const std::string sourceOwner = sym.CxxInheritedOwner.empty()
                                    ? baseName : sym.CxxInheritedOwner;
                                auto source = cxxClasses_.find(sourceOwner);
                                if (source != cxxClasses_.end())
                                {
                                    auto inheritedMethod = std::find_if(
                                        source->second.directMethods.begin(),
                                        source->second.directMethods.end(),
                                        [&](const CxxClassInfo::Method& method) {
                                            return method.raw.linkageName == sym.UniqueName;
                                        });
                                    if (inheritedMethod != source->second.directMethods.end())
                                    {
                                        const std::string inheritedKey =
                                            rawOverloadKey(inheritedMethod->raw);
                                        const bool redeclared = std::any_of(
                                            self->second.directMethods.begin(),
                                            self->second.directMethods.end(),
                                            [&](const CxxClassInfo::Method& method) {
                                                return !inheritedMethod->raw.isTemplateSpecialization
                                                    && !method.raw.isTemplateSpecialization
                                                    && !method.raw.isUsingShadow
                                                    && rawOverloadKey(method.raw) == inheritedKey;
                                            });
                                        if (redeclared) continue;
                                    }
                                }
                            }
                        }
                    }
                    if (!conflictingInheritedOperator && !present.insert(key).second) continue;
                    const uint64_t inherited = [&] {
                        auto a = cxxThisAdjust_.find(CxxThisAdjustKey(baseName, sym.UniqueName));
                        return a == cxxThisAdjust_.end() ? 0ull : a->second;
                    }();
                    /*
                     * A member whose owner sits inside a VIRTUAL base has no fixed offset along
                     * the inheritance path: the base is shared and placed by the most derived
                     * class. Re-resolve it from THIS class's own virtual-base table.
                     */
                    std::string ownerVirtualBase;
                    uint64_t insideVirtualBase = 0;
                    if (auto v = cxxThisVirtualBase_.find(CxxThisAdjustKey(baseName, sym.UniqueName));
                        v != cxxThisVirtualBase_.end())
                    {
                        ownerVirtualBase = v->second.first;
                        insideVirtualBase = v->second.second;
                    }
                    else if (b.isVirtual)
                    {
                        ownerVirtualBase = baseName;
                        insideVirtualBase = inherited;
                    }
                    uint64_t adjust = b.offsetBytes + inherited;
                    if (!ownerVirtualBase.empty())
                        for (const auto& vb : r.virtualBases)
                        {
                            const std::string vbIdentity = ResolveCxxBaseIdentity(vb);
                            if ((vbIdentity.empty() ? vb.name : vbIdentity) != ownerVirtualBase)
                                continue;
                            adjust = vb.offsetBytes + insideVirtualBase;
                            cxxThisVirtualBase_[CxxThisAdjustKey(r.name, sym.UniqueName)] =
                                { ownerVirtualBase, insideVirtualBase };
                            break;
                        }
                    sym.Parameters[0].TypeName = r.name;
                    if (sym.CxxInheritedOwner.empty()) sym.CxxInheritedOwner = baseName;
                    if (adjust != 0)
                        cxxThisAdjust_[CxxThisAdjustKey(r.name, sym.UniqueName)] = adjust;
                    functionTable[mn].push_back(std::move(sym));
                    RecordLastFunctionSymbol(mn);
                    // A named using-declaration admits only public overloads: access is public.
                    int access = cflat_cinterop::AccessPublic;
                    if (usingShadows.count(mn) == 0)
                        if (auto accessIt = bit->second.memberAccess.find(mn);
                            accessIt != bit->second.memberAccess.end())
                            access = accessIt->second;
                    noteMethodName(mn, access);
                    added = true;
                }
            }
            /*
             * Const twins (CxxConstTwinName) of an inherited, unhidden const/non-const pair are
             * cloned onto this class too, so a const derived receiver calls the base's const
             * member like clang. A name this class declares hides the base pair entirely.
             */
            for (const std::string& mn : baseMethodNames)
            {
                const bool usingNamed = usingShadows.count(mn) != 0;
                if (declaredNames.count(mn) != 0 && !usingNamed) continue;
                auto tit = functionTable.find(CxxConstTwinName(mn));
                if (tit == functionTable.end()) continue;
                std::vector<FunctionSymbol> fromBase;
                for (const FunctionSymbol& sym : tit->second)
                    if (sym.IsCxx && sym.IsMethod && !sym.Parameters.empty()
                        && sym.Parameters[0].TypeName == baseName
                        && (!usingNamed || usingAdmits(mn, sym.UniqueName))
                        && std::none_of(tit->second.begin(), tit->second.end(),
                               [&](const FunctionSymbol& other) {
                                   return !other.Parameters.empty()
                                       && other.Parameters[0].TypeName == r.name
                                       && other.UniqueName == sym.UniqueName;
                               }))
                        fromBase.push_back(sym);
                for (FunctionSymbol sym : fromBase)
                {
                    // Virtual-base placement is re-resolved per class; keep the plain call there.
                    if (b.isVirtual
                        || cxxThisVirtualBase_.count(CxxThisAdjustKey(baseName, sym.UniqueName)) != 0)
                        continue;
                    const uint64_t inherited = [&] {
                        auto a = cxxThisAdjust_.find(CxxThisAdjustKey(baseName, sym.UniqueName));
                        return a == cxxThisAdjust_.end() ? 0ull : a->second;
                    }();
                    const uint64_t adjust = b.offsetBytes + inherited;
                    sym.Parameters[0].TypeName = r.name;
                    if (sym.CxxInheritedOwner.empty()) sym.CxxInheritedOwner = baseName;
                    if (adjust != 0)
                        cxxThisAdjust_[CxxThisAdjustKey(r.name, sym.UniqueName)] = adjust;
                    functionTable[CxxConstTwinName(mn)].push_back(std::move(sym));
                    RecordLastFunctionSymbol(CxxConstTwinName(mn));
                    added = true;
                }
            }
        }
        return added;
    }

void LLVMBackend::RegisterCMacros(const std::vector<CMacroEntry>& macros)
{
        size_t registered = 0;
        for (const CMacroEntry& m : macros)
        {
            if (m.name.empty()) continue;
            if (!m.aliasTarget.empty()) continue;   // no folded value; RegisterCMacroAliases binds it
            if (globalNamedVariable.count(m.name)) continue;

            TypeAndValue tv;
            tv.VariableName = m.name;
            llvm::Constant* c = nullptr;
            std::string valSuffix;
            if (m.isString)
            {
                // Intern the string literal and register a char* global (char* matches const char* ABI).
                tv.TypeName = "char";
                tv.Pointer  = true;
                llvm::Value* strGv = CreateGlobalString(".cmacro." + m.name, m.stringValue);
                c = llvm::cast<llvm::Constant>(strGv);
                valSuffix = std::format(" = \"{}\"", m.stringValue);
            }
            else if (m.isFloat)
            {
                // Float/double macro (e.g. M_PI). Always registered as `double` - CFlat narrows at
                // use site; double matches C's default FP promotion in variadic/unprototyped calls.
                tv.TypeName = "double";
                tv.Pointer  = false;
                c = llvm::ConstantFP::get(builder->getDoubleTy(), m.floatValue);
                valSuffix = std::format(" = {}", m.floatValue);
            }
            else if (m.isFuncPtr)
            {
                // A C function-pointer macro (e.g. ((int(*)(int,int))0)) is the THIN
                // function<R(P...)>: a bare C function pointer frozen at link time. The
                // constant is just the bit pattern reinterpreted as the thin signature.
                // Force the thin marker: funcPtrTV can arrive with an empty TypeName (e.g.
                // from a cached extraction), which would make GetType pick the fat closure
                // type {ptr,ptr} for the global while the initializer below is a thin ptr -
                // a definition the verifier rejects. A C macro fn-ptr is always thin.
                tv = m.funcPtrTV;
                tv.TypeName = "__c_fn_ptr";
                tv.VariableName = m.name;
                c = llvm::ConstantExpr::getIntToPtr(
                    builder->getInt64((uint64_t)m.value), BuildThinFnPtrType(tv));
            }
            else if (m.isPointer)
            {
                // Sentinel pointer: reinterpret the bit pattern as a void* so comparisons
                // against HANDLE-returning APIs work without an explicit cast; a scalar cast
                // pointer keeps its pointee (int* for ((int*)0)).
                tv.TypeName = m.pointeeTypeName.empty() ? "void" : m.pointeeTypeName;
                tv.Pointer  = true;
                llvm::Type* i8Ptr = llvm::PointerType::get(*context, 0);
                llvm::Constant* bits = builder->getInt64((uint64_t)m.value);
                c = llvm::ConstantExpr::getIntToPtr(bits, i8Ptr);
                valSuffix = std::format(" = 0x{:x}", (uint64_t)m.value);
            }
            else if (!m.intTypeName.empty() && m.intTypeName != "__cflat_type_erased")
            {
                const std::string enumName = ResolveEnumTypeName(m.intTypeName);
                const std::string enumBacking = enumName.empty()
                    ? std::string() : GetEnumBackingType(enumName);
                tv.TypeName = enumBacking.empty() ? m.intTypeName : enumName;
                tv.Pointer = false;
                if (!enumBacking.empty())
                {
                    tv.Rare.mut().EnumBacking = enumBacking;
                    tv.IsScopedEnum = IsScopedEnumTypeName(enumName);
                    auto* enumTy = llvm::dyn_cast_or_null<llvm::IntegerType>(GetType(tv));
                    if (enumTy != nullptr)
                        c = llvm::ConstantInt::get(enumTy, llvm::APInt(
                            enumTy->getBitWidth(), (uint64_t)m.value, m.value < 0, true));
                }
                else
                {
                    unsigned bits = BitfieldStorageBits(m.intTypeName);
                    if (bits != 0)
                        c = cflat_llvm::GetIntTruncated(llvm::IntegerType::get(*context, bits),
                                                        (uint64_t)m.value);
                }
                valSuffix = ConstIntValueSuffix(tv.TypeName, m.value);
            }
            else
            {
                // Natural type unknown: width-guess from the folded value.
                bool wide = (m.value < INT32_MIN || m.value > INT32_MAX);
                tv.TypeName = wide ? "i64" : "int";
                tv.Pointer  = false;
                c = wide
                    ? static_cast<llvm::Constant*>(builder->getInt64((uint64_t)m.value))
                    : static_cast<llvm::Constant*>(builder->getInt32((uint32_t)(int32_t)m.value));
                valSuffix = ConstIntValueSuffix(tv.TypeName, m.value);
            }
            llvm::GlobalVariable* macroGlobal = CreateGlobalVariable(tv, c);
            cxxMacroGlobalNames_.insert(m.name);
            if (m.isUnnamedEnum) cxxUnnamedEnumMacros_.insert(m.name);
            // An unnamed-enum macro is spelled by its own name in C++ calls, like its enumerator.
            if (m.isUnnamedEnum && macroGlobal != nullptr)
                cxxUnnamedEnumExpressions_.emplace(macroGlobal, m.name);
            if (activeCxxRequestGroup_ != nullptr)
            {
                cxxConstantMacroNames_.insert(m.name);
                cxxConstantMacroOwnerGroup_[m.name] = activeCxxRequestGroup_->primary;
            }
            // The set also tracks imported C pointer-valued NULL macros whose C++ expansion
            // is not preserved by the C-side value import.
            if (m.isIntegerLiteralZero && c != nullptr && c->getType()->isIntegerTy()
                && c->isNullValue())
                cxxZeroIntegerMacroNames_.insert(m.name);
            else if (m.isIntegerLiteralZero && m.isPointer && c != nullptr && c->isNullValue())
                cxxZeroIntegerMacroNames_.insert(m.name);
            if (m.isIntegerLiteralZero && m.isIntegerLiteralToken && m.name != "NULL" && c != nullptr
                && c->getType()->isIntegerTy() && c->isNullValue())
                cxxLiteralZeroIntegerMacroNames_.insert(m.name);
            ++registered;

            if (auto* s = GetSymbolSink())
                s->Register(SymbolKind::Variable, m.name, m.file, m.line, m.col < 0 ? 0 : m.col,
                            (CxxUnnamedEnumDisplayName(tv.TypeName).empty() ? tv.TypeName
                                                                             : CxxUnnamedEnumDisplayName(tv.TypeName))
                                + (tv.Pointer ? "* " : " ") + m.name + valSuffix);
        }
        if (verbose && !macros.empty())
            std::cout << std::format("[verbose]   registered {} C macro constant(s) (of {} object-like candidates)\n",
                registered, macros.size());
    }

// Bind object-like macros whose body is a single identifier (`#define A B`). Runs after every
// C entity of the import is registered, so B is resolvable whatever kind of thing it names.
void LLVMBackend::RegisterCMacroAliases(const std::vector<CMacroEntry>& macros,
                                        const std::vector<CFunctionMacroEntry>& funcMacros,
                                        const std::string& fileForLsp)
{
        std::vector<CMacroEntry> candidates = pendingCInteropAliases_;
        candidates.insert(candidates.end(), macros.begin(), macros.end());

        std::unordered_map<std::string, std::string> aliasMap;
        for (const CMacroEntry& m : candidates)
            if (!m.name.empty() && !m.aliasTarget.empty()) aliasMap.emplace(m.name, m.aliasTarget);
        if (aliasMap.empty())
        {
            pendingCInteropAliases_.clear();
            return;
        }

        std::unordered_map<std::string, const CFunctionMacroEntry*> funcMacroByName;
        for (const CFunctionMacroEntry& f : funcMacros) funcMacroByName.emplace(f.name, &f);

        // An alias may name another alias (`#define A B` / `#define B fn`). Walk the chain to
        // the first name that resolves to something real; the hop cap breaks a self-reference.
        auto isCFunctionTarget = [](const std::vector<FunctionSymbol>& syms) {
            for (const FunctionSymbol& sym : syms)
                if (sym.IsCInteropDeclaration || sym.IsCInteropAlias)
                    return true;
            return false;
        };

        auto resolvable = [&](const std::string& n) {
            auto fit = functionTable.find(n);
            return (fit != functionTable.end() && isCFunctionTarget(fit->second))
                || globalNamedVariable.count(n) != 0
                || funcMacroByName.count(n) != 0 || dataStructures.count(n) != 0
                || ResolveTypeAlias(n) != n;
        };

        size_t bound = 0;
        std::vector<CFunctionMacroEntry> macroTemplateAliases;
        std::vector<CMacroEntry> unresolved;
        for (const CMacroEntry& m : candidates)
        {
            if (m.name.empty() || m.aliasTarget.empty()) continue;
            // A real declaration of the same name always wins over the alias spelling.
            if (functionTable.count(m.name) || globalNamedVariable.count(m.name)) continue;

            std::string target = m.aliasTarget;
            for (int hop = 0; hop < 16 && !resolvable(target); ++hop)
            {
                auto next = aliasMap.find(target);
                if (next == aliasMap.end() || next->second == target) break;
                target = next->second;
            }
            if (target == m.name) continue;   // self-reference

            if (auto fn = functionTable.find(target);
                fn != functionTable.end() && isCFunctionTarget(fn->second))
            {
                // Reuse the target's llvm::Function and its whole signature: the alias is a
                // second lookup name for one linkage symbol, never a new external symbol.
                for (const FunctionSymbol& sym : fn->second)
                {
                    if (!sym.IsCInteropDeclaration && !sym.IsCInteropAlias) continue;
                    FunctionSymbol aliasSym = sym;
                    aliasSym.IsCInteropAlias = true;
                    functionTable[m.name].push_back(std::move(aliasSym));
                    RecordLastFunctionSymbol(m.name);
                }
                if (auto* sink = GetSymbolSink())
                    sink->Register(SymbolKind::Function, m.name, m.file, m.line, m.col < 0 ? 0 : m.col,
                                   "#define " + m.name + " " + target);
                ++bound;
            }
            else if (auto gv = globalNamedVariable.find(target); gv != globalNamedVariable.end())
            {
                globalNamedVariable[m.name] = gv->second;
                auto gt = globalVariableTypes.find(target);
                if (gt != globalVariableTypes.end())
                {
                    TypeAndValue tv = gt->second;
                    tv.VariableName = m.name;
                    globalVariableTypes[m.name] = tv;
                }
                if (auto* sink = GetSymbolSink())
                    sink->Register(SymbolKind::Variable, m.name, m.file, m.line, m.col < 0 ? 0 : m.col,
                                   "#define " + m.name + " " + target);
                ++bound;
            }
            else if (auto fm = funcMacroByName.find(target); fm != funcMacroByName.end())
            {
                // A function-like macro is a generated CFlat template, so the alias is a second
                // template with the same parameters and body.
                CFunctionMacroEntry copy = *fm->second;
                copy.name = m.name;
                copy.file = m.file; copy.line = m.line; copy.col = m.col < 0 ? 0 : m.col;
                macroTemplateAliases.push_back(std::move(copy));
                ++bound;
            }
            else if (dataStructures.count(target) || ResolveTypeAlias(target) != target)
            {
                if (ResolveTypeAlias(m.name) == m.name && !dataStructures.count(m.name))
                {
                    RegisterTypeAlias(m.name, target);
                    RegisterTypeAliasSymbol(m.name, target, m.file, m.line, m.col < 0 ? 0 : m.col);
                    ++bound;
                }
            }
            else
            {
                // Keep unresolved aliases for a later import. An unknown identifier still stays
                // unimported, silently: a header is full of names CFlat has no business binding.
                unresolved.push_back(m);
            }
        }

        pendingCInteropAliases_.swap(unresolved);

        if (!macroTemplateAliases.empty())
            RegisterCFunctionMacros(macroTemplateAliases, fileForLsp + "@aliases");

        if (verbose && bound)
            std::cout << std::format("[verbose]   bound {} alias macro(s) (of {} candidate(s)) from {}\n",
                bound, aliasMap.size(), fileForLsp);
    }

// True when `name` lexes as one CFlat Identifier token (not a keyword such as `string`).

// Two identifiers side by side (`X DIR`, a token-pasting body) are no expression.

bool LLVMBackend::TranslateMacroBody(const CFunctionMacroEntry& m, std::string& out, bool selfNamesFunction)
{
        std::unordered_set<std::string> paramSet(m.params.begin(), m.params.end());
        out.clear();
        out.reserve(m.body.size());
        const std::string& s = m.body;
        size_t i = 0;
        bool hasContent = false;
        std::unordered_set<std::string> translatedCastTypes;

        auto macroCastType = [&](size_t open, size_t& close, std::string& flatType) {
            int depth = 1;
            close = open + 1;
            for (; close < s.size() && depth != 0; ++close)
            {
                if (s[close] == '(') ++depth;
                else if (s[close] == ')') --depth;
            }
            if (depth != 0) return false;
            --close;
            std::string spelling = s.substr(open + 1, close - open - 1);
            bool hasName = false;
            for (char ch : spelling)
            {
                if (std::isalpha((unsigned char)ch) || std::isdigit((unsigned char)ch)
                    || ch == '_' || ch == '*' || std::isspace((unsigned char)ch))
                    hasName |= std::isalpha((unsigned char)ch) || ch == '_';
                else
                    return false;
            }
            if (!hasName) return false;
            // A parenthesized macro parameter is grouping, never a cast, whatever it is named.
            std::string bare = spelling;
            std::erase_if(bare, [](char ch) { return std::isspace((unsigned char)ch); });
            if (paramSet.count(bare) != 0) return false;
            if (selfNamesFunction && bare == m.name) return false;   // `(NAME)(...)` calls the function
            TypeAndValue mapped;
            if (!MapCTypeToTypeAndValue(spelling, mapped, /*cxxBoundary*/ false)
                && !MapCTypeToTypeAndValue(spelling, mapped, /*cxxBoundary*/ true))
                return false;
            flatType = mapped.TypeName;
            if (mapped.Pointer) flatType.append(mapped.ValuePointerDepth(), '*');
            else if (mapped.ElemPointer) flatType += "*";
            translatedCastTypes.insert(flatType);
            return !flatType.empty();
        };

        // 'c' = argument list of a validated call (',' allowed);
        // 'g' = grouping paren (',' would be the comma operator, rejected).
        std::vector<char> parenCtx;
        bool pendingCallParen = false;

        while (i < s.size())
        {
            char c = s[i];
            if (std::isspace((unsigned char)c)) { out += c; ++i; continue; }

            // Block comment: /* ... */ allowed (and stripped); line comments rejected.
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') return false;
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '*')
            {
                i += 2;
                while (i + 1 < s.size() && !(s[i] == '*' && s[i + 1] == '/')) ++i;
                if (i + 1 < s.size()) i += 2;
                continue;
            }

            // Identifier: a parameter, a call into a known function, or a bare reference to
            // a known global / enum constant. Anything else (unknown name) drops the macro.
            if (std::isalpha((unsigned char)c) || c == '_')
            {
                size_t start = i;
                while (i < s.size() && (std::isalnum((unsigned char)s[i]) || s[i] == '_')) ++i;
                std::string ident = s.substr(start, i - start);
                if (paramSet.count(ident)) { out += ident; hasContent = true; continue; }

                // Peek past whitespace: an identifier followed by '(' is a call.
                size_t j = i;
                while (j < s.size() && std::isspace((unsigned char)s[j])) ++j;
                bool isCall = (j < s.size() && s[j] == '(');
                if (selfNamesFunction && ident == m.name)
                {
                    // C never re-expands a macro inside its own body: the name is the function.
                    // Spelled `(NAME)` so the call-site macro dispatch leaves it alone.
                    size_t before = out.size();
                    while (before > 0 && std::isspace((unsigned char)out[before - 1])) --before;
                    const bool wrapped = before > 0 && out[before - 1] == '(' && j < s.size() && s[j] == ')';
                    size_t k = j + 1;
                    while (wrapped && k < s.size() && std::isspace((unsigned char)s[k])) ++k;
                    pendingCallParen = isCall || (wrapped && k < s.size() && s[k] == '(');
                    out += wrapped ? ident : "(" + ident + ")";
                    hasContent = true;
                    continue;
                }
                if (isCall)
                {
                    if (!functionTable.count(ident)) return false;   // unknown callee: drop
                    pendingCallParen = true;
                }
                else if (!globalNamedVariable.count(ident))
                {
                    return false;   // unknown bare identifier (not a constant): drop
                }
                out += ident;
                hasContent = true;
                continue;
            }

            // Integer suffixes (u/U/l/L) are stripped; float suffixes kept; hex floats dropped.
            if (std::isdigit((unsigned char)c) ||
                (c == '.' && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1])))
            {
                size_t start = i;
                bool isHex = (c == '0' && i + 1 < s.size() && (s[i + 1] == 'x' || s[i + 1] == 'X'));
                if (isHex)
                {
                    i += 2;
                    while (i < s.size() && std::isxdigit((unsigned char)s[i])) ++i;
                    if (i < s.size() && (s[i] == '.' || s[i] == 'p' || s[i] == 'P'))
                        return false;   // hex float: drop
                    out += s.substr(start, i - start);
                    while (i < s.size() && (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L')) ++i;
                    hasContent = true;
                    continue;
                }

                bool isFloat = false;
                while (i < s.size() && std::isdigit((unsigned char)s[i])) ++i;
                if (i < s.size() && s[i] == '.')
                {
                    isFloat = true;
                    ++i;
                    while (i < s.size() && std::isdigit((unsigned char)s[i])) ++i;
                }
                if (i < s.size() && (s[i] == 'e' || s[i] == 'E'))
                {
                    size_t save = i;
                    ++i;
                    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
                    if (i < s.size() && std::isdigit((unsigned char)s[i]))
                    {
                        isFloat = true;
                        while (i < s.size() && std::isdigit((unsigned char)s[i])) ++i;
                    }
                    else { i = save; }   // a stray 'e' that is not an exponent
                }
                out += s.substr(start, i - start);
                if (isFloat)
                    while (i < s.size() && (s[i] == 'f' || s[i] == 'F' || s[i] == 'l' || s[i] == 'L'))
                        { out += s[i]; ++i; }
                else
                    while (i < s.size() && (s[i] == 'u' || s[i] == 'U' || s[i] == 'l' || s[i] == 'L')) ++i;
                hasContent = true;
                continue;
            }

            // Char literal: 'x' / '\n' etc. - cflat accepts the same C escape forms. The
            // closing quote must be found (respecting backslash escapes) or the macro drops.
            if (c == '\'')
            {
                size_t start = i;
                ++i;
                while (i < s.size() && s[i] != '\'')
                {
                    if (s[i] == '\\' && i + 1 < s.size()) i += 2;
                    else ++i;
                }
                if (i >= s.size()) return false;   // unterminated
                ++i;                                // closing quote
                out += s.substr(start, i - start);
                hasContent = true;
                continue;
            }

            // String literals and disallowed punctuation.
            if (c == '"')                                        return false;
            if (c == '#' || c == '[' || c == ']' || c == '.' || c == ';') return false;
            if (c == '-' && i + 1 < s.size() && s[i + 1] == '>') return false; // ->

            // Parens: track call vs grouping context so ',' is only allowed in a call's
            // argument list.
            if (c == '(')
            {
                size_t castClose = 0;
                std::string castType;
                auto castHasOperand = [&](size_t close) {
                    size_t n = close + 1;
                    while (n < s.size() && std::isspace((unsigned char)s[n])) ++n;
                    return n < s.size() && (std::isalnum((unsigned char)s[n]) || s[n] == '_'
                        || s[n] == '(' || s[n] == '-' || s[n] == '~' || s[n] == '!' || s[n] == '\'');
                };
                if (macroCastType(i, castClose, castType) && castHasOperand(castClose))
                {
                    out += "(" + castType + ")";
                    i = castClose + 1;
                    hasContent = true;
                    continue;
                }
                parenCtx.push_back(pendingCallParen ? 'c' : 'g');
                pendingCallParen = false;
                out += c; ++i; hasContent = true; continue;
            }
            if (c == ')')
            {
                if (!parenCtx.empty()) parenCtx.pop_back();
                out += c; ++i; hasContent = true; continue;
            }
            if (c == ',')
            {
                if (parenCtx.empty() || parenCtx.back() != 'c') return false; // comma operator: drop
                out += c; ++i; hasContent = true; continue;
            }

            // Two-char operators kept intact.
            if (i + 1 < s.size())
            {
                std::string two = s.substr(i, 2);
                static const std::unordered_set<std::string> twoChar = {
                    "<=", ">=", "==", "!=", "&&", "||", "<<", ">>"
                };
                if (twoChar.count(two)) { out += two; i += 2; hasContent = true; continue; }
            }

            // Single-character operators.
            static const std::string allowedSingle = "+-*/%&|^~!<>?:";
            if (allowedSingle.find(c) != std::string::npos)
            {
                out += c;
                ++i;
                hasContent = true;
                continue;
            }

            return false; // anything else: reject
        }

        if (!hasContent) return false;
        while (!out.empty() && std::isspace((unsigned char)out.back())) out.pop_back();
        if (out.empty()) return false;

        // Strip parens around bare identifiers: '(n)' is a C-style cast in CFlat grammar,
        // but never strip call-argument parens (preceded by identifier char).
        size_t pos = 0;
        while ((pos = out.find('(', pos)) != std::string::npos)
        {
            size_t prevPos = pos;
            while (prevPos > 0 && std::isspace((unsigned char)out[prevPos - 1])) --prevPos;
            if (prevPos > 0)
            {
                char prev = out[prevPos - 1];
                if (std::isalnum((unsigned char)prev) || prev == '_') { ++pos; continue; }
            }
            // The argument list of a `(NAME)(...)` self-call is not a grouping paren.
            auto followsSelfCallee = [&]() {
                size_t k = prevPos;
                auto skipBack = [&]() { while (k > 0 && std::isspace((unsigned char)out[k - 1])) --k; };
                if (k == 0 || out[k - 1] != ')') return false;
                --k;
                skipBack();
                if (k < m.name.size() || out.compare(k - m.name.size(), m.name.size(), m.name) != 0) return false;
                k -= m.name.size();
                skipBack();
                return k > 0 && out[k - 1] == '(';
            };
            if (selfNamesFunction && followsSelfCallee())
            {
                ++pos;
                continue;
            }
            size_t inner = pos + 1;
            while (inner < out.size() && std::isspace((unsigned char)out[inner])) ++inner;
            if (inner >= out.size() ||
                !(std::isalpha((unsigned char)out[inner]) || out[inner] == '_'))
            {
                ++pos; continue;
            }
            size_t identEnd = inner;
            while (identEnd < out.size() &&
                   (std::isalnum((unsigned char)out[identEnd]) || out[identEnd] == '_'))
                ++identEnd;
            size_t after = identEnd;
            while (after < out.size() && std::isspace((unsigned char)out[after])) ++after;
            if (after >= out.size() || out[after] != ')') { ++pos; continue; }
            const std::string innerName = out.substr(inner, identEnd - inner);
            if ((!paramSet.count(innerName) && translatedCastTypes.count(innerName))
                || (selfNamesFunction && innerName == m.name))
            {
                ++pos;
                continue;
            }
            out.replace(pos, after + 1 - pos, out.substr(inner, identEnd - inner));
            // Stay at pos: the rewrite may expose another stripping opportunity.
        }
        return true;
    }

// __VA_ARGS__ becomes `extras` synthetic parameters (cflat_va0, ...). As clang: __VA_OPT__(x)
// keeps x only with arguments, and `, ## __VA_ARGS__` drops the comma when there are none.
std::string LLVMBackend::ExpandVaText(const std::string& text, size_t extras, bool& ok)
{
        auto isIdentStart = [](char c) { return std::isalpha((unsigned char)c) || c == '_'; };
        auto isIdentChar = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
        std::string out;
        for (size_t i = 0; i < text.size();)
        {
            const char c = text[i];
            if (c == '#')
            {
                // Only `, ## __VA_ARGS__` pastes; any other '#' is refused.
                size_t j = i + 1;
                if (j >= text.size() || text[j] != '#') { ok = false; return {}; }
                ++j;
                while (j < text.size() && std::isspace((unsigned char)text[j])) ++j;
                if (text.substr(j, 11) != "__VA_ARGS__") { ok = false; return {}; }
                if (extras == 0)
                {
                    while (!out.empty() && std::isspace((unsigned char)out.back())) out.pop_back();
                    if (out.empty() || out.back() != ',') { ok = false; return {}; }
                    out.pop_back();
                }
                i = j;
                continue;
            }
            if (isIdentStart(c))
            {
                size_t end = i;
                while (end < text.size() && isIdentChar(text[end])) ++end;
                const std::string ident = text.substr(i, end - i);
                if (ident == "__VA_OPT__")
                {
                    size_t open = end;
                    while (open < text.size() && std::isspace((unsigned char)text[open])) ++open;
                    if (open >= text.size() || text[open] != '(') { ok = false; return {}; }
                    int depth = 0;
                    size_t close = open;
                    for (; close < text.size(); ++close)
                    {
                        if (text[close] == '(') ++depth;
                        else if (text[close] == ')' && --depth == 0) break;
                    }
                    if (close >= text.size()) { ok = false; return {}; }
                    if (extras != 0)
                    {
                        out += ExpandVaText(text.substr(open + 1, close - open - 1), extras, ok);
                        if (!ok) return {};
                    }
                    i = close + 1;
                    continue;
                }
                if (ident == "__VA_ARGS__")
                {
                    for (size_t k = 0; k < extras; ++k)
                    {
                        if (k) out += ", ";
                        out += "cflat_va" + std::to_string(k);
                    }
                }
                else
                    out += ident;
                i = end;
                continue;
            }
            out += c;
            ++i;
        }
        return out;
}

bool LLVMBackend::ExpandVariadicMacroBody(const CFunctionMacroEntry& m, size_t extras, CFunctionMacroEntry& out)
{
        if (!m.variadic || m.params.empty() || m.params.back() != "__VA_ARGS__") return false;
        out = m;
        out.variadic = false;
        out.params.pop_back();
        for (size_t k = 0; k < extras; ++k) out.params.push_back("cflat_va" + std::to_string(k));
        bool ok = true;
        out.body = ExpandVaText(m.body, extras, ok);
        return ok && !out.params.empty()
            && std::all_of(out.params.begin(), out.params.end(), IsPlainCFlatIdentifier);
}

void LLVMBackend::EnsureVariadicMacroArity(const std::string& name, size_t totalArgs)
{
        auto found = cxxVariadicMacros_.find(name);
        if (found == cxxVariadicMacros_.end()) return;
        const CFunctionMacroEntry source = found->second;
        const size_t named = source.params.size() - 1;
        if (totalArgs < named) return;
        const size_t extras = totalArgs - named;
        if (!cxxVariadicArityEmitted_.insert(name + "/" + std::to_string(extras)).second) return;
        if (functionTable.count(name) || globalNamedVariable.count(name)) return;

        CFunctionMacroEntry expanded;
        std::string translatedBody;
        if (!ExpandVariadicMacroBody(source, extras, expanded)
            || !TranslateMacroBody(expanded, translatedBody) || HasAdjacentIdentifiers(translatedBody))
        {
            if (verbose) std::cout << std::format("[verbose]   reject macro {} at {} arguments\n", name, totalArgs);
            return;
        }
        std::string generated = "auto " + name + "<";
        for (size_t i = 0; i < expanded.params.size(); ++i)
        {
            if (i) generated += ", ";
            generated += "T" + std::to_string(i);
        }
        generated += ">(";
        for (size_t i = 0; i < expanded.params.size(); ++i)
        {
            if (i) generated += ", ";
            generated += "T" + std::to_string(i) + " " + expanded.params[i];
        }
        generated += ") { return (" + translatedBody + "); }\n";
        pendingMacroSources_.push_back({ source.file + "@cmacros", std::move(generated) });
        ProcessPendingMacroSources();
}

/*
 * A C macro evaluates each argument only where, and as often as, its body uses it; the lowered
 * call evaluates every argument once. So a side-effecting argument is refused unless its
 * parameter is used exactly once in an unconditional position of the body.
 */
std::string LLVMBackend::CMacroArgumentError(const std::string& name, size_t argc,
                                             const std::vector<bool>& sideEffects)
{
        // An argument-free C++ macro is called with no argument evaluated (IsCxxArgumentFreeMacro).
        if (cxxArgumentFreeMacros_.count(name) != 0 && gts.genericFunctionTemplates.count(name) == 0)
            return {};
        CFunctionMacroEntry def;
        bool variadic = false;
        auto variadicDef = cxxVariadicMacros_.find(name);
        if (variadicDef != cxxVariadicMacros_.end())
        {
            variadic = true;
            const size_t named = variadicDef->second.params.size() - 1;
            if (argc < named || !ExpandVariadicMacroBody(variadicDef->second, argc - named, def)) return {};
        }
        else
        {
            auto fixed = cMacroDefs_.find(name);
            if (fixed == cMacroDefs_.end() || fixed->second.params.size() != argc) return {};
            def = fixed->second;
        }
        // Tokens in order: identifiers, "#", "##", "(", ")", ",", ":", "?", "&&", "||", "->", "[", "]", ".",
        // and "op" for any other punctuator. Literals are skipped.
        struct Tok { std::string text; bool ident; };
        std::vector<Tok> toks;
        const std::string& s = def.body;
        for (size_t i = 0; i < s.size();)
        {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (std::isalpha(c) || c == '_')
            {
                size_t j = i;
                while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) ++j;
                toks.push_back({ s.substr(i, j - i), true });
                i = j;
            }
            else if (std::isdigit(c))
            {
                while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_')) ++i;
            }
            else if (c == '"' || c == '\'')
            {
                const char quote = s[i++];
                while (i < s.size() && s[i] != quote) i += s[i] == '\\' ? 2 : 1;
                ++i;
            }
            else if (c == '#')
            {
                const bool pasted = i + 1 < s.size() && s[i + 1] == '#';
                toks.push_back({ pasted ? "##" : "#", false });
                i += pasted ? 2 : 1;
            }
            else if ((c == '&' || c == '|') && i + 1 < s.size() && s[i + 1] == c)
            {
                toks.push_back({ s.substr(i, 2), false });
                i += 2;
            }
            else if (c == '-' && i + 1 < s.size() && s[i + 1] == '>')
            {
                toks.push_back({ "->", false });
                i += 2;
            }
            else if (std::strchr("(),:?[].", c) != nullptr)
            {
                toks.push_back({ std::string(1, static_cast<char>(c)), false });
                ++i;
            }
            else
            {
                // Any other punctuator ends a sizeof name chain (or is a unary operator of its operand).
                if (!std::isspace(c)) toks.push_back({ "op", false });
                ++i;
            }
        }
        // Regions: a sizeof/typeof operand (parenthesized, or a name with its postfix chain) is
        // unevaluated; a ?: arm, or the right side of && / ||, is conditional. A region ends at the
        // closing paren enclosing it; an operator region also ends at ',', '?', or ':' at its depth;
        // a name chain ends at the first token that cannot continue a postfix operand.
        enum class Kind { SizeofParen, SizeofChain, Ternary, Logical };
        struct Region { int depth; Kind kind; bool ternaryThen; };
        std::vector<Region> open;
        std::vector<size_t> uncond(def.params.size(), 0), cond(def.params.size(), 0), unev(def.params.size(), 0);
        int depth = 0;
        bool pendingUnevaluated = false;
        auto dropLogical = [&] {
            while (!open.empty() && open.back().kind == Kind::Logical && open.back().depth == depth) open.pop_back();
        };
        for (size_t i = 0; i < toks.size(); ++i)
        {
            const Tok& t = toks[i];
            const bool wasPending = pendingUnevaluated;
            pendingUnevaluated = false;
            const bool chainToken = t.ident || t.text == "." || t.text == "->" || t.text == "[" || t.text == "]"
                || t.text == "(" || t.text == ")";
            if (!chainToken)
                while (!open.empty() && open.back().kind == Kind::SizeofChain) open.pop_back();
            // `sizeof -x` / `sizeof *p`: a unary operator keeps the operand unevaluated.
            if (!t.ident && t.text == "op")
            {
                pendingUnevaluated = wasPending;
                continue;
            }
            if (t.ident)
            {
                if (t.text == "sizeof" || t.text == "alignof" || t.text == "_Alignof"
                    || t.text == "typeof" || t.text == "__typeof__" || t.text == "__typeof")
                {
                    pendingUnevaluated = true;
                    continue;
                }
                // sizeof NAME: the operand is the name and its postfix chain.
                if (wasPending) open.push_back({ depth, Kind::SizeofChain, false });
                const auto param = std::find(def.params.begin(), def.params.end(), t.text);
                if (param == def.params.end()) continue;
                // Stringized or pasted tokens are not evaluations.
                const bool prevSpecial = i > 0 && !toks[i - 1].ident
                    && (toks[i - 1].text == "#" || toks[i - 1].text == "##");
                const bool nextPaste = i + 1 < toks.size() && toks[i + 1].text == "##";
                if (prevSpecial || nextPaste) continue;
                const size_t index = static_cast<size_t>(param - def.params.begin());
                const bool unevaluated = std::any_of(open.begin(), open.end(), [](const Region& r) {
                    return r.kind == Kind::SizeofParen || r.kind == Kind::SizeofChain;
                });
                if (unevaluated) unev[index]++;
                else (open.empty() ? uncond : cond)[index]++;
                continue;
            }
            if (t.text == "(")
            {
                ++depth;
                if (wasPending || (!open.empty() && open.back().kind == Kind::SizeofChain))
                    open.push_back({ depth, Kind::SizeofParen, false });
            }
            else if (t.text == ")")
            {
                --depth;
                while (!open.empty() && open.back().depth > depth) open.pop_back();
            }
            else if (t.text == ",")
            {
                dropLogical();
                while (!open.empty() && open.back().kind == Kind::Ternary && open.back().depth == depth)
                    open.pop_back();
            }
            else if (t.text == "?")
            {
                dropLogical();
                open.push_back({ depth, Kind::Ternary, true });
            }
            else if (t.text == ":")
            {
                dropLogical();
                if (!open.empty() && open.back().kind == Kind::Ternary && open.back().ternaryThen
                    && open.back().depth == depth)
                    open.back().ternaryThen = false;
            }
            else if (t.text == "&&" || t.text == "||")
                open.push_back({ depth, Kind::Logical, false });
        }
        const bool anyUse = std::any_of(def.params.begin(), def.params.end(), [&](const std::string& p) {
            return std::find_if(toks.begin(), toks.end(), [&](const Tok& t) { return t.ident && t.text == p; }) != toks.end();
        });
        // A variadic macro whose body names no parameter never evaluates its arguments (matches clang).
        if (variadic && !anyUse) return {};
        for (size_t a = 0; a < def.params.size() && a < argc && a < sideEffects.size(); ++a)
        {
            if (!sideEffects[a]) continue;
            if (uncond[a] == 1 && cond[a] == 0) continue;
            // cflat_vaN is the expanded spelling of the variadic tail.
            const std::string& param = def.params[a];
            const std::string shown = param.rfind("cflat_va", 0) == 0 ? std::string("__VA_ARGS__") : param;
            const size_t uses = uncond[a] + cond[a];
            if (uses == 0 && unev[a] == 0)
                return LocalizeMessage("macro '{}' drops argument '{}'; an argument with side effects would be evaluated where C does not evaluate it",
                                       { def.name, shown });
            if (uses <= 1)
                return LocalizeMessage("macro '{}' uses argument '{}' only in a conditional or unevaluated position; an argument with side effects would be evaluated a different number of times than in C",
                                       { def.name, shown });
            return LocalizeMessage("macro '{}' uses argument '{}' {} times; an argument with side effects would be evaluated a different number of times than in C",
                                   { def.name, shown, std::to_string(uses) });
        }
        return {};
}

void LLVMBackend::RegisterCFunctionMacros(const std::vector<CFunctionMacroEntry>& funcMacros,
                                 const std::string& fileForLsp,
                                 std::vector<CFunctionMacroEntry>* retryMacros)
{
        if (funcMacros.empty()) return;

        // A macro and an inline function from one header: C expands `NAME(...)` and keeps every
        // other use of the name for the function, so the macro gets its own template name.
        auto shadowsSameHeaderInline = [&](const CFunctionMacroEntry& m) {
            const std::filesystem::path macroFile =
                std::filesystem::path(m.file.empty() ? fileForLsp : m.file).lexically_normal();
            if (m.variadic || macroFile.empty() || globalNamedVariable.count(m.name) != 0)
                return false;
            if (auto c = cInlineBodyRequests_.find(m.name); c != cInlineBodyRequests_.end())
                return std::filesystem::path(c->second.header).lexically_normal() == macroFile;
            auto cxx = cxxFunctionSignatures_.find(m.name);
            return cxx != cxxFunctionSignatures_.end()
                && std::any_of(cxx->second.begin(), cxx->second.end(), [&](const CSigEntry& sig) {
                       return sig.isInline && !sig.file.empty()
                           && std::filesystem::path(sig.file).lexically_normal() == macroFile;
                   });
        };

        std::string generated;
        generated.reserve(funcMacros.size() * 60);
        size_t accepted = 0, rejected = 0, skipped = 0;

        for (const auto& m : funcMacros)
        {
            const bool shadow = functionTable.count(m.name) != 0 && shadowsSameHeaderInline(m);
            if (shadow)
            {
                std::string translatedBody;
                if (m.params.empty() || !std::all_of(m.params.begin(), m.params.end(), IsPlainCFlatIdentifier)
                    || !TranslateMacroBody(m, translatedBody, true) || HasAdjacentIdentifiers(translatedBody))
                {
                    ++skipped;
                    if (verbose) std::cout << std::format("[verbose]   skip macro {}: same-name inline function, body not translated\n", m.name);
                    continue;
                }
                const std::string templateName = "__cflat_cmacro_" + m.name;
                cMacroShadowTemplates_[m.name] = templateName;
                cMacroDefs_.insert_or_assign(templateName, m);
                generated += "auto " + templateName + "<";
                for (size_t i = 0; i < m.params.size(); ++i)
                    generated += (i ? ", T" : "T") + std::to_string(i);
                generated += ">(";
                for (size_t i = 0; i < m.params.size(); ++i)
                    generated += (i ? ", T" : "T") + std::to_string(i) + " " + m.params[i];
                generated += ") { return (" + translatedBody + "); }\n";
                ++accepted;
                continue;
            }
            if (functionTable.count(m.name) ||
                globalNamedVariable.count(m.name))
            {
                ++skipped;
                if (verbose) std::cout << std::format("[verbose]   skip macro {}: name already defined\n", m.name);
                continue;
            }

            if (activeCxxRequestGroup_ != nullptr
                && activeCxxRequestGroup_->primary < cxxImportGroups_.size())
            {
                importedCxxFunctionMacros_.insert(m.name);
                cxxFunctionMacros_.insert(m.name);
                cxxFunctionOwnerGroup_.try_emplace(m.name, activeCxxRequestGroup_->primary);
            }

            // A variadic macro has no template until a call fixes its arity (EnsureVariadicMacroArity).
            if (m.variadic && !m.params.empty() && m.params.back() == "__VA_ARGS__")
            {
                cxxVariadicMacros_[m.name] = m;
                ++accepted;
                continue;
            }

            // Only generic templates are bound, and `auto F<>()` is no CFlat syntax.
            if (m.params.empty())
            {
                ++rejected;
                if (verbose) std::cout << std::format("[verbose]   reject macro {}: no parameters\n", m.name);
                continue;
            }
            // A parameter spelled like a CFlat keyword (`string`) cannot name a parameter.
            if (!std::all_of(m.params.begin(), m.params.end(), IsPlainCFlatIdentifier))
            {
                ++rejected;
                if (verbose) std::cout << std::format("[verbose]   reject macro {}: parameter name is a CFlat keyword\n", m.name);
                continue;
            }

            std::string translatedBody;
            if (!TranslateMacroBody(m, translatedBody) || HasAdjacentIdentifiers(translatedBody))
            {
                ++rejected;
                // A rejected macro may still be called through a C++ free function that evaluates the arguments.
                if (!m.variadic) cMacroDefs_.insert_or_assign(m.name, m);
                if (retryMacros != nullptr)
                    retryMacros->push_back(m);
                if (verbose) std::cout << std::format("[verbose]   reject macro {}: body uses unsupported tokens\n", m.name);
                continue;
            }
            cMacroDefs_.insert_or_assign(m.name, m);
            generated += "auto " + m.name + "<";
            for (size_t i = 0; i < m.params.size(); ++i)
            {
                if (i) generated += ", ";
                generated += "T" + std::to_string(i);
            }
            generated += ">(";
            for (size_t i = 0; i < m.params.size(); ++i)
            {
                if (i) generated += ", ";
                generated += "T" + std::to_string(i) + " " + m.params[i];
            }
            generated += ") { return (" + translatedBody + "); }\n";
            ++accepted;
        }

        if (verbose)
            std::cout << std::format("[verbose]   function-like C macros: {} translated, {} rejected, {} skipped (already defined) from {}\n",
                accepted, rejected, skipped, fileForLsp);

        if (!generated.empty())
            pendingMacroSources_.push_back({ fileForLsp + "@cmacros", std::move(generated) });
    }

/*
 * Text quoted from the front end is prefixed with its source, so the clause reads as relayed
 * from another compiler rather than as a cflat diagnostic. Deliberately NOT an executable name:
 * a header bind drives clang's front end in-process (CompilerInstance::ExecuteAction), so no
 * clang binary is spawned here - unlike the .c and link paths, which really do run clang-cl and
 * lld-link and name those. Clang carries no message catalog (its diagnostics are English format
 * strings baked into clang/include/clang/Basic/Diagnostic*Kinds.td), so this clause stays
 * English in every locale - naming the source says why.
 */
static constexpr const char* kClangDiagPrefix = "clang";

void LLVMBackend::ReportOrphanHeader(const std::vector<std::string>& headerPaths,
                                     const std::string& clangErr, bool cxxMode)
{
        std::string name = std::filesystem::path(headerPaths.front()).filename().string();
        const char* lang = cxxMode ? "C++" : "C";
        std::string detail = clangErr.empty()
            ? std::string("a required type is undefined")
            : std::format("{}: {}", kClangDiagPrefix, clangErr);
        if (headerPaths.size() > 1)
        {
            std::string grp;
            for (size_t i = 0; i < headerPaths.size(); ++i)
                grp += (i ? ", \"" : "\"") + std::filesystem::path(headerPaths[i]).filename().string() + "\"";
            LogRawError(std::format(
                "{} header '{}' did not compile in this group ({}). Reorder the group so the "
                "prerequisite header comes first, or add the missing one: import {{ {} }};",
                lang, name, detail, grp));
            return;
        }
        LogRawError(std::format(
            "{} header '{}' does not compile on its own ({}). It likely needs a prerequisite "
            "header included first. Import them together as one group so they share a single "
            "translation unit, e.g. import {{ \"prerequisite.h\", \"{}\" }};",
            lang, name, detail, name));
    }

void LLVMBackend::ReportUncompilableHeader(const std::vector<std::string>& headerPaths,
                                           const std::string& clangErr, bool cxxMode)
{
        std::string name = std::filesystem::path(headerPaths.front()).filename().string();
        std::string detail = clangErr.empty()
            ? std::format("{} reported an error in it", kClangDiagPrefix)
            : std::format("{}: {}", kClangDiagPrefix, clangErr);
        LogRawError(std::format(
            "{} header '{}' does not compile ({}). Nothing in it can be bound until that "
            "error is fixed.", cxxMode ? "C++" : "C", name, detail));
    }

bool LLVMBackend::CompileCHeader(const std::string& headerPath, const std::vector<std::string>& extraDefines,
                        bool cppMode)
{
        return CompileCHeaderGroup(std::vector<std::string>{ headerPath }, extraDefines, cppMode);
    }

bool LLVMBackend::CompileCHeaderGroup(const std::vector<std::string>& headerPaths,
                             const std::vector<std::string>& extraDefines,
                             bool cppMode)
{
        if (headerPaths.empty()) return true;

        std::vector<std::string> realPaths;
        realPaths.reserve(headerPaths.size());
        for (const auto& h : headerPaths)
        {
            llvm::SmallString<256> rp;
            realPaths.push_back(!llvm::sys::fs::real_path(h, rp) ? rp.str().str() : h);
            RecordDependency(realPaths.back());
        }
        const std::string& fileForLsp = realPaths.front();

        size_t cHeaderMacroGroupIndex = static_cast<size_t>(-1);
        if (!cppMode)
        {
            auto existing = std::find_if(cHeaderMacroGroups_.begin(), cHeaderMacroGroups_.end(),
                [&](const CHeaderMacroGroup& group) {
                    return group.headers == realPaths && group.defines == extraDefines;
                });
            if (existing == cHeaderMacroGroups_.end())
            {
                cHeaderMacroGroups_.push_back({ realPaths, extraDefines, realPaths });
                cHeaderMacroGroupIndex = cHeaderMacroGroups_.size() - 1;
            }
            else
            {
                cHeaderMacroGroupIndex = static_cast<size_t>(
                    std::distance(cHeaderMacroGroups_.begin(), existing));
                existing->dependencyFiles.insert(existing->dependencyFiles.end(),
                                                 realPaths.begin(), realPaths.end());
            }
        }
        auto rememberMacroDependencies = [&](const std::vector<std::string>& paths) {
            if (cHeaderMacroGroupIndex >= cHeaderMacroGroups_.size()) return;
            auto& known = cHeaderMacroGroups_[cHeaderMacroGroupIndex].dependencyFiles;
            for (const std::string& path : paths)
                if (std::find(known.begin(), known.end(), path) == known.end())
                    known.push_back(path);
        };

        // The C++ link decision must not depend on whether the parse ran: a warm in-memory or
        // disk cache hit skips ExtractCHeaderClang entirely, and the flag would stay false.
        if (cppMode) cppInteropUsed_ = true;

        /*
         * Same reason the flag above is set here: a concrete C++ type request must see this group's
         * headers and defines even when no parse ran for it in this analysis. The group is THIS
         * import statement only - every request this import triggers compiles against it, and no
         * other import can change that translation unit or its cache identity.
         */
        size_t cxxGroupIndex = static_cast<size_t>(-1);
        CxxRequestGroup cxxGroup;
        if (cppMode)
        {
            cxxGroupIndex = FindOrAddCxxImportGroup(realPaths, extraDefines);
            // A standard-library header is a template catalog the walk deliberately skips, so no
            // record of it is ever registered - seed its namespace here or `std.vector<int>` could
            // never be requested at all.
            for (const auto& h : realPaths)
            {
                if (IsSystemCxxHeaderPath(h))
                {
                    cxxForeignNamespaces_.insert("std");
                    cxxImportGroups_[cxxGroupIndex].namespaces.insert("std");
                    // The nested names ("std::chrono") are harvested separately: they must not
                    // become request leads, they only mark a dotted path as a namespace path.
                    CollectHeaderNamespaceNames(h, cxxNestedNamespaceNames_);
                }
                else
                {
                    CollectHeaderNamespaceNames(h, cxxForeignNamespaces_,
                                                &cxxImportGroups_[cxxGroupIndex].namespaces);
                }
            }
            cxxGroup = MakeCxxRequestGroup(cxxGroupIndex, {});
        }
        CxxRequestGroupScope cxxGroupGuard(*this, cppMode ? &cxxGroup : nullptr);
        // A cache hit skips extraction, which is what seeds the group's namespaces; replay the
        // stored ones so group candidate order - and so request attribution - matches cold.
        auto replayCxxGroupNamespaces = [&](const std::vector<std::string>& names) {
            if (!cppMode || cxxGroupIndex >= cxxImportGroups_.size()) return;
            for (const auto& name : names)
            {
                cxxForeignNamespaces_.insert(name);
                cxxImportGroups_[cxxGroupIndex].namespaces.insert(name);
            }
        };
        auto replayAnonymousNamespaceClassNames = [&](const std::vector<std::string>& names) {
            if (!cppMode) return;
            for (const auto& name : names)
                if (!name.empty())
                {
                    cxxAnonymousNamespaceClassNames_.insert(name);
                    if (cxxGroupIndex < cxxImportGroups_.size())
                        cxxImportGroups_[cxxGroupIndex].anonymousNamespaceClassNames.insert(name);
                }
        };

        // Best-effort alias retry: a macro that still cannot be resolved is dropped, exactly as
        // the first registration pass drops it. A real header carries many such macros.
        bool aliasRetryFailed = false;
        auto macroUsesObjectAlias = [](const auto& macro, const auto& aliases) {
            std::unordered_set<std::string> params(macro.params.begin(), macro.params.end());
            std::unordered_set<std::string> aliasNames;
            for (const auto& alias : aliases)
                if (!alias.name.empty() && !alias.aliasTarget.empty()) aliasNames.insert(alias.name);
            size_t i = 0;
            while (i < macro.body.size())
            {
                if (!std::isalpha((unsigned char)macro.body[i]) && macro.body[i] != '_')
                {
                    ++i;
                    continue;
                }
                size_t start = i++;
                while (i < macro.body.size()
                       && (std::isalnum((unsigned char)macro.body[i]) || macro.body[i] == '_')) ++i;
                std::string ident = macro.body.substr(start, i - start);
                if (!params.count(ident) && aliasNames.count(ident)) return true;
            }
            return false;
        };
        auto rewriteObjectAliases = [&](CFunctionMacroEntry macro, const auto& aliases) {
            std::unordered_map<std::string, std::string> aliasMap;
            for (const auto& alias : aliases)
                if (!alias.name.empty() && !alias.aliasTarget.empty())
                    aliasMap.emplace(alias.name, alias.aliasTarget);
            std::unordered_set<std::string> params(macro.params.begin(), macro.params.end());
            auto resolve = [&](const std::string& name) {
                std::string current = name;
                std::unordered_set<std::string> seen;
                for (int depth = 0; depth < 16; ++depth)
                {
                    auto it = aliasMap.find(current);
                    if (it == aliasMap.end()) return current;
                    if (!seen.insert(current).second) { aliasRetryFailed = true; return current; }
                    current = it->second;
                }
                aliasRetryFailed = true;
                return current;
            };

            std::string rewritten;
            rewritten.reserve(macro.body.size());
            size_t i = 0;
            while (i < macro.body.size())
            {
                if (!std::isalpha((unsigned char)macro.body[i]) && macro.body[i] != '_')
                {
                    rewritten += macro.body[i++];
                    continue;
                }
                size_t start = i++;
                while (i < macro.body.size()
                       && (std::isalnum((unsigned char)macro.body[i]) || macro.body[i] == '_')) ++i;
                std::string ident = macro.body.substr(start, i - start);
                if (!params.count(ident) && aliasMap.count(ident)) rewritten += resolve(ident);
                else rewritten += ident;
            }
            macro.body = std::move(rewritten);
            return macro;
        };
        auto expandFunctionMacroAliases = [&](CFunctionMacroEntry macro,
                                               const auto& aliases, const auto& functionMacros) {
            std::unordered_map<std::string, std::string> aliasMap;
            for (const auto& alias : aliases)
                if (!alias.name.empty() && !alias.aliasTarget.empty())
                    aliasMap.emplace(alias.name, alias.aliasTarget);
            std::unordered_map<std::string, const CFunctionMacroEntry*> functionMacroMap;
            for (const auto& functionMacro : functionMacros)
                functionMacroMap.emplace(functionMacro.name, &functionMacro);
            std::unordered_set<std::string> params(macro.params.begin(), macro.params.end());

            auto resolve = [&](const std::string& name) {
                std::string current = name;
                std::unordered_set<std::string> seen;
                for (int depth = 0; depth < 16; ++depth)
                {
                    auto it = aliasMap.find(current);
                    if (it == aliasMap.end()) return current;
                    if (!seen.insert(current).second) { aliasRetryFailed = true; return current; }
                    current = it->second;
                }
                aliasRetryFailed = true;
                return current;
            };
            auto substitute = [](const CFunctionMacroEntry& functionMacro,
                                 const std::vector<std::string>& arguments) {
                std::unordered_map<std::string, std::string> replacements;
                for (size_t i = 0; i < functionMacro.params.size(); ++i)
                    replacements.emplace(functionMacro.params[i], arguments[i]);
                std::string result;
                size_t i = 0;
                while (i < functionMacro.body.size())
                {
                    if (!std::isalpha((unsigned char)functionMacro.body[i])
                        && functionMacro.body[i] != '_')
                    {
                        result += functionMacro.body[i++];
                        continue;
                    }
                    size_t start = i++;
                    while (i < functionMacro.body.size()
                           && (std::isalnum((unsigned char)functionMacro.body[i])
                               || functionMacro.body[i] == '_')) ++i;
                    std::string ident = functionMacro.body.substr(start, i - start);
                    auto replacement = replacements.find(ident);
                    result += replacement == replacements.end() ? ident : replacement->second;
                }
                return result;
            };

            for (int pass = 0; pass < 16; ++pass)
            {
                bool expanded = false;
                size_t i = 0;
                while (i < macro.body.size())
                {
                    if (!std::isalpha((unsigned char)macro.body[i]) && macro.body[i] != '_')
                    {
                        ++i;
                        continue;
                    }
                    size_t start = i++;
                    while (i < macro.body.size()
                           && (std::isalnum((unsigned char)macro.body[i]) || macro.body[i] == '_')) ++i;
                    std::string ident = macro.body.substr(start, i - start);
                    if (params.count(ident)) continue;
                    size_t open = i;
                    while (open < macro.body.size() && std::isspace((unsigned char)macro.body[open])) ++open;
                    auto functionMacro = functionMacroMap.find(resolve(ident));
                    if (aliasRetryFailed) return macro;
                    if (open >= macro.body.size() || macro.body[open] != '(' || functionMacro == functionMacroMap.end())
                        continue;

                    size_t close = open + 1;
                    int depth = 1;
                    size_t argumentStart = close;
                    std::vector<std::string> arguments;
                    while (close < macro.body.size() && depth > 0)
                    {
                        if (macro.body[close] == '(') ++depth;
                        else if (macro.body[close] == ')') --depth;
                        if (depth == 1 && macro.body[close] == ',')
                        {
                            arguments.push_back(macro.body.substr(argumentStart, close - argumentStart));
                            argumentStart = close + 1;
                        }
                        ++close;
                    }
                    if (depth != 0) { aliasRetryFailed = true; return macro; }
                    if (close - 1 > argumentStart || !functionMacro->second->params.empty())
                        arguments.push_back(macro.body.substr(argumentStart, close - 1 - argumentStart));
                    if (arguments.size() != functionMacro->second->params.size())
                        { aliasRetryFailed = true; return macro; }

                    std::string replacement = substitute(*functionMacro->second, arguments);
                    macro.body.replace(start, close - start, replacement);
                    expanded = true;
                    break;
                }
                if (!expanded) return macro;
            }
            aliasRetryFailed = true;
            return macro;
        };

        // Fold headers, include-dirs, and defines: same header under different roots/defines or
        // standalone vs. grouped must not share a stale cache entry.
        std::string cacheKey;
        cacheKey += "|T" + CInteropTargetTriple();
        for (const auto& rp : realPaths)       cacheKey += "|H" + rp;
        for (const auto& inc : cIncludeDirs_)  cacheKey += "|I" + inc;
        for (const auto& def : cDefines_)      cacheKey += "|D" + def;
        for (const auto& def : extraDefines)   cacheKey += "|d" + def;
        // C and C++ mode bind the same header differently (qualified names, linkage names),
        // so they must never share a cache entry.
        if (cppMode) cacheKey += "|CXX|STD" + cppStandard_;
        /*
         * LSP analysis binds a C++ group with assumeInlineDefinitions instead of emitDefinitions:
         * every inline member gets a linkage name and a callable surface, but no body is emitted
         * and the companion bitcode stays EMPTY. Sharing one key with a real compile would let the
         * compile adopt that empty companion and bind bodies nothing ever emits - a link-time
         * "undefined symbol" with no diagnostic. The mode is part of the identity of the result.
         */
        const bool cxxDefinitionsEmitted = cppMode && symbolSink_ == nullptr;
        if (cppMode) cacheKey += cxxDefinitionsEmitted ? "|EDEF" : "|EDECL";
        // The cached bindings were produced by THIS compiler's C type mapper, and an upgrade
        // can change it (e.g. the LP64 `long` width). Without the compiler's identity in the
        // key, a stale entry silently outlives the code that wrote it.
        cacheKey += "|C" + CompilerBuildStamp();

        const int64_t includeHashTime = (int64_t)std::filesystem::file_time_type::clock::now()
                                            .time_since_epoch().count();
        uint64_t currentHash = 0;
        bool haveHash = false;
        // Content hashes this call already has (the headers below, then the included files the
        // extraction's namespace scan hashed from clang's buffers).
        std::unordered_map<std::string, std::pair<uint64_t, int64_t>> knownHashes;
        auto hashNow = [&]() -> uint64_t {
            if (!haveHash)
            {
                currentHash = 14695981039346656037ULL;
                for (const auto& rp : realPaths)
                {
                    uint64_t h = 0;
                    const bool hashed = cppMode
                        ? HashCxxHeaderFileContents(rp, h, /*force*/ true)
                        : HashFileContents(rp, h);
                    if (hashed) knownHashes.emplace(rp,
                        std::pair<uint64_t, int64_t>{h, includeHashTime});
                    currentHash ^= h; currentHash *= 1099511628211ULL;
                }
                haveHash = true;
            }
            return currentHash;
        };

        std::error_code mtEc;
        std::filesystem::file_time_type currentMtime{};
        std::vector<int64_t> headerMtimes;
        headerMtimes.reserve(realPaths.size());
        for (const auto& rp : realPaths)
        {
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(rp, ec);
            if (ec)
            {
                if (!mtEc) mtEc = ec;
                headerMtimes.push_back(0);
                continue;
            }
            headerMtimes.push_back((int64_t)mt.time_since_epoch().count());
            if (mt > currentMtime) currentMtime = mt;
        }
        const uint64_t refusalGroupKey = CHeaderDiskCacheKey(
            realPaths, cIncludeDirs_, cDefines_, extraDefines,
            targetWindows_, CInteropTargetTriple(), cppMode, cxxDefinitionsEmitted,
            cppStandard_, ProgramTargetCPUFeatures().first,
            ProgramTargetCPUFeatures().second, cDebugInfo_, HeaderSysroot());
        // The demand companion keys on the entry a compile stores, which an LSP reads too.
        const uint64_t demandEntryKey = cppMode && !cxxDefinitionsEmitted
            ? CHeaderDiskCacheKey(realPaths, cIncludeDirs_, cDefines_, extraDefines,
                                  targetWindows_, CInteropTargetTriple(), cppMode,
                                  /*cxxDefinitionsEmitted*/ true, cppStandard_,
                                  ProgramTargetCPUFeatures().first,
                                  ProgramTargetCPUFeatures().second, cDebugInfo_, HeaderSysroot())
            : refusalGroupKey;

        std::vector<CSigEntry> hitSigs;
        std::vector<std::string> hitDepPaths;
        std::vector<CHeaderDep> hitDeps;
        std::vector<CEnumEntry> hitEnums;
        std::vector<CRecordEntry> hitRecords;
        std::vector<CMacroEntry> hitMacros;
        std::vector<CFunctionMacroEntry> hitFuncMacros;
        std::vector<CGlobalEntry> hitGlobals;
        std::vector<cflat_cinterop::RawDynamicInitializer> hitDynamicInitializers;
        std::vector<std::pair<std::string, std::string>> hitAliases;
        std::vector<CTypeAliasEntry> hitTypeAliases;
        std::vector<std::pair<std::string, std::string>> hitUsingDirectives;
        std::vector<std::pair<std::string, std::string>> hitNamespaceAliases;
        std::vector<std::pair<std::string, std::string>> hitClassUsings;
        std::vector<cflat_cinterop::RawFunctionTemplate> hitFunctionTemplates;
        std::vector<cflat_cinterop::RawClassTemplate> hitClassTemplates;
        std::vector<std::string> hitClassTemplateNames;
        std::vector<std::string> hitVariableTemplateNames;
        std::vector<std::pair<std::string, std::string>> hitVariableTemplateDependencies;
        std::vector<std::string> hitClassTemplateSpecializations;
        std::vector<std::string> hitGroupNamespaces;
        std::vector<std::string> hitAnonymousNamespaceClassNames;
        std::vector<cflat_cinterop::RawFunctionPointerAbi> hitFunctionPointerAbis;
        std::string hitCxxBitcode;
        std::string hitDemandKey;
        uint64_t hitDemandHash = 0;
        cflat_cinterop::ExtractResult::DemandReplayChunk hitDemandReplayChunk;
        bool hit = false;
        {
            std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
            auto cacheIt = cFileSigCache_.find(cacheKey);
            if (!mtEc && cacheIt != cFileSigCache_.end() && CxxDemandEntryUsable(cppMode))
            {
                CFileSigCacheEntry& entry = cacheIt->second;
                hitDemandKey = entry.cxxDemandGroupKey;
                hitDemandHash = entry.hash;
                hitDemandReplayChunk = entry.cxxDemandReplayChunk;
                if (entry.mtime == currentMtime)
                {
                    if (verbose) std::cout << std::format("[verbose] C header cache hit (mtime) for {}\n", fileForLsp);
                    SetCInteropTargetFacts(entry.longDoubleWidth, entry.longDoubleIsIEEEDouble,
                                           entry.targetTriple);
                    TouchCFileSigEntry(cacheKey, entry);
                    hitSigs = entry.sigs; hitEnums = entry.enums; hitRecords = entry.records;
                    hitMacros = entry.macros; hitFuncMacros = entry.funcMacros; hitGlobals = entry.globals;
                    hitDynamicInitializers = entry.cxxDynamicInitializerSymbols;
                    hitAliases = entry.recordAliases; hit = true;
                    hitTypeAliases = entry.typeAliases;
                    hitUsingDirectives = entry.usingDirectives;
                    hitNamespaceAliases = entry.namespaceAliases;
                    hitClassUsings = entry.classUsings;
                    hitFunctionTemplates = entry.functionTemplates;
                    hitClassTemplates = entry.classTemplates;
                    hitClassTemplateNames = entry.classTemplateNames;
                    hitVariableTemplateNames = entry.variableTemplateNames;
                    hitVariableTemplateDependencies = entry.variableTemplateDependencies;
                    hitClassTemplateSpecializations = entry.classTemplateSpecializations;
                    hitGroupNamespaces = entry.cxxGroupNamespaces;
                    hitAnonymousNamespaceClassNames = entry.anonymousNamespaceClassNames;
                    hitFunctionPointerAbis = entry.functionPointerAbis;
                    hitCxxBitcode = entry.cxxBitcode;
                    for (const auto& dep : entry.deps) hitDepPaths.push_back(dep.path);
                    hitDeps = entry.deps;
                }
                else if (hashNow() == entry.hash)
                {
                    if (verbose) std::cout << std::format("[verbose] C header cache hit (hash) for {}\n", fileForLsp);
                    SetCInteropTargetFacts(entry.longDoubleWidth, entry.longDoubleIsIEEEDouble,
                                           entry.targetTriple);
                    entry.mtime = currentMtime;
                    TouchCFileSigEntry(cacheKey, entry);
                    hitSigs = entry.sigs; hitEnums = entry.enums; hitRecords = entry.records;
                    hitMacros = entry.macros; hitFuncMacros = entry.funcMacros; hitGlobals = entry.globals;
                    hitDynamicInitializers = entry.cxxDynamicInitializerSymbols;
                    hitAliases = entry.recordAliases; hit = true;
                    hitTypeAliases = entry.typeAliases;
                    hitUsingDirectives = entry.usingDirectives;
                    hitNamespaceAliases = entry.namespaceAliases;
                    hitClassUsings = entry.classUsings;
                    hitFunctionTemplates = entry.functionTemplates;
                    hitClassTemplates = entry.classTemplates;
                    hitClassTemplateNames = entry.classTemplateNames;
                    hitVariableTemplateNames = entry.variableTemplateNames;
                    hitVariableTemplateDependencies = entry.variableTemplateDependencies;
                    hitClassTemplateSpecializations = entry.classTemplateSpecializations;
                    hitGroupNamespaces = entry.cxxGroupNamespaces;
                    hitAnonymousNamespaceClassNames = entry.anonymousNamespaceClassNames;
                    hitFunctionPointerAbis = entry.functionPointerAbis;
                    hitCxxBitcode = entry.cxxBitcode;
                    for (const auto& dep : entry.deps) hitDepPaths.push_back(dep.path);
                    hitDeps = entry.deps;
                }
            }
        }
        if (hit)
        {
            rememberMacroDependencies(hitDepPaths);
            if (cppMode) NoteCxxDynamicInitializers(hitDynamicInitializers);
            for (const auto& classTemplate : hitClassTemplates)
                cxxClassTemplateParameters_[classTemplate.name] = classTemplate;
            if (!cppMode && std::ranges::any_of(hitSigs, [](const CSigEntry& sig) { return sig.isInline; }))
            {
                std::vector<std::string> hashFiles = hitDepPaths;
                hashFiles.insert(hashFiles.end(), realPaths.begin(), realPaths.end());
                std::sort(hashFiles.begin(), hashFiles.end());
                hashFiles.erase(std::unique(hashFiles.begin(), hashFiles.end()), hashFiles.end());
                auto sharedHashFiles = std::make_shared<const std::vector<std::string>>(std::move(hashFiles));
                for (CSigEntry& sig : hitSigs)
                    if (sig.isInline)
                    {
                        sig.inlineDefines = extraDefines;
                        sig.inlineHeaders = realPaths;
                        sig.inlineHashFiles = sharedHashFiles;
                    }
            }
            // A memory hit carries the storing analysis' mapped CFlat names; remap C++ signatures
            // on registration exactly like a disk hit does.
            for (CSigEntry& sig : hitSigs) sig.needsCxxRebind = sig.isCxx;
            NoteCxxDemandEntry(hitDemandKey, hitDemandHash, demandEntryKey,
                               cxxDemandLiveKeys_.count(cacheKey) == 0);
            if (!hitDemandKey.empty() && activeCxxRequestGroup_ != nullptr)
                NoteCxxDemandReplayChunk(*activeCxxRequestGroup_, hitDemandReplayChunk);
            if (cppMode) RememberCxxGroupReachableFiles(cxxGroupIndex, hitDepPaths);
            if (cppMode) RememberCxxGroupClosureContent(cxxGroupIndex, hitDeps);
            if (cppMode && cxxGroupIndex < cxxImportGroups_.size())
            {
                cxxImportGroups_[cxxGroupIndex].specializedTemplates.insert(
                    hitClassTemplateSpecializations.begin(), hitClassTemplateSpecializations.end());
                for (const auto& [owner, dependency] : hitVariableTemplateDependencies)
                    cxxImportGroups_[cxxGroupIndex].variableTemplateDependencies[owner].insert(dependency);
            }
            replayCxxGroupNamespaces(hitGroupNamespaces);
            replayAnonymousNamespaceClassNames(hitAnonymousNamespaceClassNames);
            // The C++ definitions this header needed were emitted on the cold run; relink the very
            // same bitcode instead of running CodeGen again.
            AdoptCxxCompanionBitcode(hitCxxBitcode);
            RegisterCEnums(hitEnums, fileForLsp, cppMode, cxxGroupIndex);
            // Records before sigs so struct-by-value signatures resolve to the same types.
            RegisterCRecords(hitRecords, fileForLsp);
            // After the enum backings and records, so an alias maps to its CFlat name.
            if (cppMode)
                CheckCxxNamespaceConflicts(hitSigs, hitEnums, hitTypeAliases, hitGlobals, hitRecords,
                                           hitClassTemplateNames, hitVariableTemplateNames,
                                           hitClassUsings, hitFunctionTemplates, fileForLsp);
            RegisterRecordAliases(hitAliases);
            RegisterTypeAliasSymbols(hitTypeAliases, cppMode);
            if (cppMode) RegisterCxxUsingDirectives(hitUsingDirectives);
            if (cppMode) RegisterCxxNamespaceAliases(hitNamespaceAliases);
            if (cppMode)
                RegisterCxxFunctionTemplates(hitFunctionTemplates, cxxGroupIndex, fileForLsp);
            RegisterCxxFunctionPointerAbis(hitFunctionPointerAbis);
            if (cppMode && activeCxxRequestGroup_ != nullptr)
            {
                if (cxxGroupIndex < cxxImportGroups_.size())
                    for (const auto& name : hitClassTemplateNames)
                        cxxImportGroups_[cxxGroupIndex].publishedNames.insert(name);
                // Cache-hit replay: the group still owns these names. Signature types are bound
                // on first lookup here too, so the warm path matches the cold one.
                PublishCxxGroupNames(activeCxxRequestGroup_->primary, hitRecords);
            }
            else
                RequestCxxSignatureTypes(hitSigs);
            RegisterCSignatures(hitSigs, fileForLsp);
            RegisterCEnums(hitEnums, fileForLsp, cppMode, cxxGroupIndex);
            RegisterCMacros(hitMacros);
            std::vector<CFunctionMacroEntry> retryMacros;
            RegisterCFunctionMacros(hitFuncMacros, fileForLsp, &retryMacros);
            RegisterCGlobals(hitGlobals, fileForLsp, cxxGroupIndex);
            RegisterCMacroAliases(hitMacros, hitFuncMacros, fileForLsp);
            std::vector<CFunctionMacroEntry> aliasRetries;
            for (const auto& m : retryMacros)
                if (macroUsesObjectAlias(m, hitMacros))
                {
                    aliasRetryFailed = false;
                    CFunctionMacroEntry rewritten = rewriteObjectAliases(m, hitMacros);
                    if (!aliasRetryFailed)
                        rewritten = expandFunctionMacroAliases(rewritten, hitMacros, hitFuncMacros);
                    std::string translated;
                    if (!aliasRetryFailed && TranslateMacroBody(rewritten, translated))
                        aliasRetries.push_back(std::move(rewritten));
                }
            RegisterCFunctionMacros(aliasRetries, fileForLsp + "@alias-retry");
            ClearCHeaderRefusal(refusalGroupKey);
            if (cppMode) ReportCxxHeaderParseSummary(cxxGroup);
            return true;
        }

        // Persistent disk cache (every import). On hit, preloads the in-memory cache and
        // registers decls, skipping the clang header parse entirely.
        std::filesystem::path cHeaderCacheDir = GetCHeaderCacheDir();
        const uint64_t diskKey = refusalGroupKey;
        /*
         * LSP analysis never writes a C++ header entry, so its own key is never on disk. It reads
         * the entry a compile stored instead - the surface the compiler binds - without the
         * companion bitcode, and never deletes it: a compile owns that file.
         */
        const bool readCompiledEntry = cppMode && !cxxDefinitionsEmitted;
        const uint64_t loadKey = readCompiledEntry
            ? CHeaderDiskCacheKey(realPaths, cIncludeDirs_, cDefines_, extraDefines,
                                  targetWindows_, CInteropTargetTriple(), cppMode,
                                  /*cxxDefinitionsEmitted*/ true, cppStandard_,
                                  ProgramTargetCPUFeatures().first,
                                  ProgramTargetCPUFeatures().second, cDebugInfo_, HeaderSysroot())
            : diskKey;
        if (!mtEc && !cHeaderCacheDir.empty())
        {
            CFileSigCacheEntry diskEntry;
            std::string diskMissReason;
            bool diskHit;
            {
                llvm::TimeTraceScope loadScope("CHeaderJsonLoad", fileForLsp);
                diskHit = TryLoadCHeaderDiskCache(cHeaderCacheDir, loadKey, currentMtime, hashNow,
                                                  diskEntry, /*expectedRequestKey*/ {},
                                                  /*requireBitcode*/ false, &diskMissReason,
                                                  /*removeOnMiss*/ !readCompiledEntry);
            }
            if (!diskHit && verbose && diskMissReason != "missing entry")
                std::cout << std::format("[verbose] C header disk cache miss for {} ({})\n",
                                         fileForLsp, diskMissReason);
            if (diskHit && readCompiledEntry) diskEntry.cxxBitcode.clear();
            if (diskHit && !CxxDemandEntryUsable(cppMode)) diskHit = false;
            if (diskHit)
            {
                NoteCxxDemandEntry(diskEntry.cxxDemandGroupKey, diskEntry.hash, demandEntryKey,
                                   /*served*/ true);
                if (cppMode)
                    NoteCxxDynamicInitializers(diskEntry.cxxDynamicInitializerSymbols);
                if (!diskEntry.cxxDemandGroupKey.empty() && activeCxxRequestGroup_ != nullptr)
                    NoteCxxDemandReplayChunk(*activeCxxRequestGroup_,
                                             diskEntry.cxxDemandReplayChunk);
                // The output's up-to-date check must see the transitive includes on a hit too.
                std::vector<std::string> diskDepPaths;
                for (const auto& dep : diskEntry.deps)
                {
                    RecordDependency(dep.path);
                    diskDepPaths.push_back(dep.path);
                }
                rememberMacroDependencies(diskDepPaths);
                if (cppMode) RememberCxxGroupReachableFiles(cxxGroupIndex, diskDepPaths);
                if (cppMode) RememberCxxGroupClosureContent(cxxGroupIndex, diskEntry.deps);
                for (const auto& classTemplate : diskEntry.classTemplates)
                    cxxClassTemplateParameters_[classTemplate.name] = classTemplate;
                replayCxxGroupNamespaces(diskEntry.cxxGroupNamespaces);
                replayAnonymousNamespaceClassNames(diskEntry.anonymousNamespaceClassNames);
                if (verbose) std::cout << std::format("[verbose] C header disk cache hit for {}\n", fileForLsp);
                {
                    std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
                    InsertCFileSigEntry(cacheKey, CFileSigCacheEntry(diskEntry), verbose);
                }
                llvm::TimeTraceScope registerScope("CHeaderRegister", fileForLsp);
                { llvm::TimeTraceScope chrStep("CHR:AdoptCxxCompanionBitcode"); AdoptCxxCompanionBitcode(diskEntry.cxxBitcode); }
                SetCInteropTargetFacts(diskEntry.longDoubleWidth,
                                       diskEntry.longDoubleIsIEEEDouble,
                                       diskEntry.targetTriple);
                { llvm::TimeTraceScope chrStep("CHR:RegisterCEnums"); RegisterCEnums(diskEntry.enums, fileForLsp, cppMode, cxxGroupIndex); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCRecords"); RegisterCRecords(diskEntry.records, fileForLsp); }
                if (cppMode)
                    { llvm::TimeTraceScope chrStep("CHR:CheckCxxNamespaceConflicts"); CheckCxxNamespaceConflicts(diskEntry.sigs, diskEntry.enums,
                                               diskEntry.typeAliases, diskEntry.globals,
                                               diskEntry.records, diskEntry.classTemplateNames,
                                               diskEntry.variableTemplateNames,
                                               diskEntry.classUsings, diskEntry.functionTemplates, fileForLsp); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterRecordAliases"); RegisterRecordAliases(diskEntry.recordAliases); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterTypeAliasSymbols"); RegisterTypeAliasSymbols(diskEntry.typeAliases, cppMode); }
                if (cppMode) { llvm::TimeTraceScope chrStep("CHR:RegisterCxxUsingDirectives"); RegisterCxxUsingDirectives(diskEntry.usingDirectives); }
                if (cppMode) { llvm::TimeTraceScope chrStep("CHR:RegisterCxxNamespaceAliases"); RegisterCxxNamespaceAliases(diskEntry.namespaceAliases); }
                if (cppMode)
                    { llvm::TimeTraceScope chrStep("CHR:RegisterCxxFunctionTemplates"); RegisterCxxFunctionTemplates(diskEntry.functionTemplates, cxxGroupIndex, fileForLsp); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCxxFunctionPointerAbis"); RegisterCxxFunctionPointerAbis(diskEntry.functionPointerAbis); }
                if (cppMode && activeCxxRequestGroup_ != nullptr)
                {
                    if (cxxGroupIndex < cxxImportGroups_.size())
                    {
                        for (const auto& name : diskEntry.classTemplateNames)
                            cxxImportGroups_[cxxGroupIndex].publishedNames.insert(name);
                        cxxImportGroups_[cxxGroupIndex].specializedTemplates.insert(
                            diskEntry.classTemplateSpecializations.begin(),
                            diskEntry.classTemplateSpecializations.end());
                        for (const auto& [owner, dependency] : diskEntry.variableTemplateDependencies)
                            cxxImportGroups_[cxxGroupIndex].variableTemplateDependencies[owner].insert(
                                dependency);
                    }
                    { llvm::TimeTraceScope chrStep("CHR:PublishCxxGroupNames"); PublishCxxGroupNames(activeCxxRequestGroup_->primary, diskEntry.records); }
                }
                else
                    { llvm::TimeTraceScope chrStep("CHR:RequestCxxSignatureTypes"); RequestCxxSignatureTypes(diskEntry.sigs); }
                if (!cppMode && std::ranges::any_of(diskEntry.sigs,
                                                    [](const CSigEntry& sig) { return sig.isInline; }))
                {
                    std::vector<std::string> hashFiles;
                    hashFiles.reserve(hashFiles.size() + diskEntry.deps.size());
                    for (const auto& dep : diskEntry.deps) hashFiles.push_back(dep.path);
                    hashFiles.insert(hashFiles.end(), realPaths.begin(), realPaths.end());
                    std::sort(hashFiles.begin(), hashFiles.end());
                    hashFiles.erase(std::unique(hashFiles.begin(), hashFiles.end()), hashFiles.end());
                    auto sharedHashFiles = std::make_shared<const std::vector<std::string>>(std::move(hashFiles));
                    for (CSigEntry& sig : diskEntry.sigs)
                        if (sig.isInline)
                        {
                            sig.inlineDefines = extraDefines;
                            sig.inlineHeaders = realPaths;
                            sig.inlineHashFiles = sharedHashFiles;
                        }
                }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCSignatures"); RegisterCSignatures(diskEntry.sigs, fileForLsp); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCEnums"); RegisterCEnums(diskEntry.enums, fileForLsp, cppMode, cxxGroupIndex); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCMacros"); RegisterCMacros(diskEntry.macros); }
                std::vector<CFunctionMacroEntry> retryMacros;
                { llvm::TimeTraceScope chrStep("CHR:RegisterCFunctionMacros"); RegisterCFunctionMacros(diskEntry.funcMacros, fileForLsp, &retryMacros); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCGlobals"); RegisterCGlobals(diskEntry.globals, fileForLsp, cxxGroupIndex); }
                { llvm::TimeTraceScope chrStep("CHR:RegisterCMacroAliases"); RegisterCMacroAliases(diskEntry.macros, diskEntry.funcMacros, fileForLsp); }
                std::vector<CFunctionMacroEntry> aliasRetries;
                for (const auto& m : retryMacros)
                    if (macroUsesObjectAlias(m, diskEntry.macros))
                    {
                        aliasRetryFailed = false;
                        CFunctionMacroEntry rewritten = rewriteObjectAliases(m, diskEntry.macros);
                        if (!aliasRetryFailed)
                            rewritten = expandFunctionMacroAliases(rewritten, diskEntry.macros, diskEntry.funcMacros);
                        std::string translated;
                        if (!aliasRetryFailed && TranslateMacroBody(rewritten, translated))
                            aliasRetries.push_back(std::move(rewritten));
                    }
                RegisterCFunctionMacros(aliasRetries, fileForLsp + "@alias-retry");
                ClearCHeaderRefusal(refusalGroupKey);
                if (cppMode) ReportCxxHeaderParseSummary(cxxGroup);
                return true;
            }
        }

        const std::string refusalKey = CHeaderRefusalValidityKey(
            refusalGroupKey, realPaths, headerMtimes, hashNow());
        std::string refusalText;
        std::string refusalStalePath;
        if (LookupCHeaderRefusal(refusalGroupKey, refusalKey, refusalText, refusalStalePath))
        {
            if (verbose)
                std::cout << std::format(
                    "[verbose] C header negative MRU hit for {}\n", fileForLsp);
            ReportUncompilableHeader(headerPaths, refusalText, cppMode);
            return false;
        }
        if (verbose && !refusalStalePath.empty())
            std::cout << std::format(
                "[verbose] C header negative MRU stale: {} changed\n", refusalStalePath);

        std::vector<CSigEntry> sigs;
        std::vector<CEnumEntry> enums;
        std::vector<CRecordEntry> records;
        std::vector<CMacroEntry> macros;
        std::vector<CFunctionMacroEntry> funcMacros;
        std::vector<CGlobalEntry> globals;
        std::vector<std::pair<std::string, std::string>> aliases;
        std::vector<CTypeAliasEntry> typeAliases;
        std::vector<cflat_cinterop::RawFunctionTemplate> functionTemplates;
        std::vector<cflat_cinterop::RawClassTemplate> classTemplates;
        std::vector<std::string> classTemplateNames;
        std::vector<std::string> anonymousNamespaceClassNames;
        std::vector<std::string> variableTemplateNames;
        std::vector<std::pair<std::string, std::string>> variableTemplateDependencies;
        std::vector<std::string> classTemplateSpecializations;
        std::vector<std::pair<std::string, std::string>> usingDirectives;
        std::vector<std::pair<std::string, std::string>> namespaceAliases;
        std::vector<std::pair<std::string, std::string>> classUsings;
        std::vector<cflat_cinterop::RawFunctionPointerAbi> functionPointerAbis;
        std::vector<cflat_cinterop::RawDynamicInitializer> dynamicInitializers;
        uint64_t longDoubleWidth = 0;
        bool longDoubleIsIEEEDouble = false;
        std::string targetTriple;
        // Collect the transitive include set so the disk entry can validate it: every import is
        // cached, so an edit to an indirectly included header must invalidate the entry.
        bool wantDeps = !cHeaderCacheDir.empty();
        std::vector<std::string> includes;
        std::string cxxBitcode;   // M5 companion module for this group, empty for C imports
        // Request entries are pruned after publication only when their ownership marker is old.
        // A C++ group counts its own parses (AttachCxxHeaderParseGuard); a C header counts here.
        if (!cppMode && !CountTuParse("C header", std::format("{:016x}", refusalGroupKey), fileForLsp,
                                    "header extraction"))
            return false;
        std::unordered_set<std::string> namespacesBeforeExtract;
        {
            // All C entities are extracted in one full parse (plus a cheap preprocess-only prepass
            // for macro names). Uses clang C++ API, not clang-cl or libclang.
            llvm::TimeTraceScope extractScope("CHeaderExtract", fileForLsp);
            bool prereqFailure = false;
            bool headerFailure = false;
            std::string prereqMsg;
            if (cppMode && cxxGroupIndex < cxxImportGroups_.size())
                namespacesBeforeExtract = cxxImportGroups_[cxxGroupIndex].namespaces;
            pendingCxxDemandGroupKey_.clear();
            pendingCxxDemandReplayChunk_ = {};
            cxxEarlyClosureDeps_.clear();
            hashNow();
            includeHashSink_ = wantDeps ? &knownHashes : nullptr;
            struct SinkReset { std::unordered_map<std::string, std::pair<uint64_t, int64_t>>*& sink;
                               ~SinkReset() { sink = nullptr; } } sinkReset{includeHashSink_};
            if (!ExtractCHeaderClang(realPaths, includeHashTime, sigs, enums, records, macros,
                                     funcMacros, globals,
                                     aliases, typeAliases, extraDefines, &includes,
                                     &prereqFailure, &prereqMsg, &headerFailure, cppMode, &cxxBitcode,
                                     &functionPointerAbis, &longDoubleWidth,
                                     &longDoubleIsIEEEDouble, &targetTriple, &functionTemplates,
                                     &usingDirectives, &namespaceAliases, &classTemplateNames,
                                     &variableTemplateNames,
                                     &classUsings, &classTemplateSpecializations, &classTemplates,
                                     &dynamicInitializers, &variableTemplateDependencies,
                                     &anonymousNamespaceClassNames))
            {
                if (prereqFailure)
                    ReportOrphanHeader(headerPaths, prereqMsg, cppMode);
                else if (headerFailure)
                {
                    std::vector<CHeaderRefusalDep> refusalDeps;
                    if (CaptureCHeaderRefusalDeps(includes, refusalDeps))
                        RememberCHeaderRefusal(refusalGroupKey, refusalKey, prereqMsg,
                                               std::move(refusalDeps));
                    ReportUncompilableHeader(headerPaths, prereqMsg, cppMode);
                }
                return false;
            }
            replayAnonymousNamespaceClassNames(anonymousNamespaceClassNames);
            rememberMacroDependencies(includes);
            if (cppMode) NoteCxxDynamicInitializers(dynamicInitializers);
            // C inline demand inputs, computed once per group (never per signature, never C++:
            // C++ inline bodies come from the companion module).
            if (!cppMode && std::ranges::any_of(sigs, [](const CSigEntry& sig) { return sig.isInline; }))
            {
                std::vector<std::string> hashFiles = includes;
                hashFiles.insert(hashFiles.end(), realPaths.begin(), realPaths.end());
                std::erase_if(hashFiles, [](const std::string& path) {
                    std::error_code ec;
                    return !std::filesystem::is_regular_file(path, ec);
                });
                std::sort(hashFiles.begin(), hashFiles.end());
                hashFiles.erase(std::unique(hashFiles.begin(), hashFiles.end()), hashFiles.end());
                auto sharedHashFiles = std::make_shared<const std::vector<std::string>>(std::move(hashFiles));
                for (auto& sig : sigs)
                    if (sig.isInline)
                    {
                        sig.inlineHeaders = realPaths;
                        sig.inlineHashFiles = sharedHashFiles;
                    }
            }
        }
        for (const auto& classTemplate : classTemplates)
            cxxClassTemplateParameters_[classTemplate.name] = classTemplate;
        if (cppMode) RememberCxxGroupReachableFiles(cxxGroupIndex, includes);
        if (cppMode && cxxGroupIndex < cxxImportGroups_.size())
        {
            cxxImportGroups_[cxxGroupIndex].specializedTemplates.insert(
                classTemplateSpecializations.begin(), classTemplateSpecializations.end());
            for (const auto& [owner, dependency] : variableTemplateDependencies)
                cxxImportGroups_[cxxGroupIndex].variableTemplateDependencies[owner].insert(dependency);
        }
        std::vector<std::string> seededGroupNamespaces;
        if (cppMode && cxxGroupIndex < cxxImportGroups_.size())
        {
            for (const auto& name : cxxImportGroups_[cxxGroupIndex].namespaces)
                if (namespacesBeforeExtract.count(name) == 0) seededGroupNamespaces.push_back(name);
            std::sort(seededGroupNamespaces.begin(), seededGroupNamespaces.end());
        }

        if (!mtEc)
        {
            llvm::TimeTraceScope cacheScope("CHeaderCacheAssemble");
            CFileSigCacheEntry entry;
            entry.mtime = currentMtime;
            entry.hash  = hashNow();
            entry.longDoubleWidth = longDoubleWidth;
            entry.longDoubleIsIEEEDouble = longDoubleIsIEEEDouble;
            entry.targetTriple = targetTriple;
            entry.sigs  = sigs;
            entry.functionTemplates = functionTemplates;
            entry.classTemplates = classTemplates;
            entry.classTemplateNames = classTemplateNames;
            entry.variableTemplateNames = variableTemplateNames;
            entry.variableTemplateDependencies = variableTemplateDependencies;
            entry.classTemplateSpecializations = classTemplateSpecializations;
            entry.anonymousNamespaceClassNames = anonymousNamespaceClassNames;
            entry.cxxGroupNamespaces = seededGroupNamespaces;
            entry.enums = enums;
            entry.records = records;
            entry.macros = macros;
            entry.funcMacros = funcMacros;
            entry.globals = globals;
            entry.recordAliases = aliases;
            entry.typeAliases = typeAliases;
            entry.usingDirectives = usingDirectives;
            entry.namespaceAliases = namespaceAliases;
            entry.classUsings = classUsings;
            entry.functionPointerAbis = functionPointerAbis;
            entry.cxxDynamicInitializerSymbols = dynamicInitializers;
            entry.cxxBitcode = cxxBitcode;
            entry.cxxDemandGroupKey = std::move(pendingCxxDemandGroupKey_);
            pendingCxxDemandGroupKey_.clear();
            entry.cxxDemandReplayChunk = std::move(pendingCxxDemandReplayChunk_);
            pendingCxxDemandReplayChunk_ = {};
            if (!entry.cxxDemandGroupKey.empty())
            {
                NoteCxxDemandEntry(entry.cxxDemandGroupKey, entry.hash, demandEntryKey,
                                   /*served*/ false);
                cxxDemandLiveKeys_.insert(cacheKey);
            }
            // Keep only real on-disk paths in the transitive dependency list.
            // Non-existent deps would otherwise poison every later cache validation.
            if (wantDeps && !cxxEarlyClosureDeps_.empty())
            {
                // Already hashed before registration (see ExtractCHeaderClang).
                for (const auto& inc : includes) RecordDependency(inc);
                entry.deps = std::move(cxxEarlyClosureDeps_);
                cxxEarlyClosureDeps_.clear();
            }
            else if (wantDeps)
            {
                CollectCHeaderDependencies(includes, knownHashes, entry.deps);
                for (const auto& inc : includes) RecordDependency(inc);
                if (cppMode) RememberCxxGroupClosureContent(cxxGroupIndex, entry.deps);
            }
            // --run is read-only: never persist the header cache to disk.
            // The in-memory entry still serves this compile.
            // Nor does LSP analysis write: its entry carries a bound surface with no bodies
            // (see the cache-key comment above), which is not a result a compile may reuse.
            if (!runMode_ && symbolSink_ == nullptr && !cHeaderCacheDir.empty())
                ScheduleCHeaderDiskCacheWrite(cHeaderCacheDir, diskKey, currentMtime, hashNow(),
                                              CFileSigCacheEntry(entry));
            std::lock_guard<std::mutex> lock(cFileSigCacheMutex_);
            InsertCFileSigEntry(cacheKey, std::move(entry), verbose);
        }

        // Records were already registered inside ExtractCHeaderClang.
        {
            llvm::TimeTraceScope registerScope("CHeaderRegister", fileForLsp);
            if (cppMode)
                { llvm::TimeTraceScope chrStep("CHR:CheckCxxNamespaceConflicts"); CheckCxxNamespaceConflicts(sigs, enums, typeAliases, globals, records,
                                           classTemplateNames, variableTemplateNames, classUsings,
                                           functionTemplates, fileForLsp); }
            if (cppMode)
                { llvm::TimeTraceScope chrStep("CHR:RegisterCxxFunctionTemplates"); RegisterCxxFunctionTemplates(functionTemplates, cxxGroupIndex, fileForLsp); }
            if (cppMode && cxxGroupIndex < cxxImportGroups_.size())
            {
                for (const auto& name : classTemplateNames)
                    cxxImportGroups_[cxxGroupIndex].publishedNames.insert(name);
                cxxImportGroups_[cxxGroupIndex].specializedTemplates.insert(
                    classTemplateSpecializations.begin(), classTemplateSpecializations.end());
            }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCSignatures"); RegisterCSignatures(sigs, fileForLsp); }
            if (!cppMode) { llvm::TimeTraceScope chrStep("CHR:RegisterTypeAliasSymbols"); RegisterTypeAliasSymbols(typeAliases, false); }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCEnums"); RegisterCEnums(enums, fileForLsp, cppMode, cxxGroupIndex); }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCMacros"); RegisterCMacros(macros); }
            std::vector<CFunctionMacroEntry> retryMacros;
            { llvm::TimeTraceScope chrStep("CHR:RegisterCFunctionMacros"); RegisterCFunctionMacros(funcMacros, fileForLsp, &retryMacros); }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCGlobals"); RegisterCGlobals(globals, fileForLsp, cxxGroupIndex); }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCMacroAliases"); RegisterCMacroAliases(macros, funcMacros, fileForLsp); }
            std::vector<CFunctionMacroEntry> aliasRetries;
            for (const auto& m : retryMacros)
                if (macroUsesObjectAlias(m, macros))
                {
                    aliasRetryFailed = false;
                    CFunctionMacroEntry rewritten = rewriteObjectAliases(m, macros);
                    if (!aliasRetryFailed)
                        rewritten = expandFunctionMacroAliases(rewritten, macros, funcMacros);
                    std::string translated;
                    if (!aliasRetryFailed && TranslateMacroBody(rewritten, translated))
                        aliasRetries.push_back(std::move(rewritten));
                }
            { llvm::TimeTraceScope chrStep("CHR:RegisterCFunctionMacros"); RegisterCFunctionMacros(aliasRetries, fileForLsp + "@alias-retry"); }
        }
        ClearCHeaderRefusal(refusalGroupKey);
        return true;
    }

/*
 * ============================================================================================
 * M4b - foreign NONTRIVIAL C++ class lifetime
 *
 * Everything below serves ONE invariant: a nontrivial imported C++ object is created, copied,
 * moved and destroyed by its own C++ special members, on storage CFlat allocated, and never by
 * a CFlat bitwise store. The declaration site allocates the slot and calls a constructor INTO
 * it (see MainListener::TryDeclareForeignCxxLocal); the destructor is registered as the class's
 * CFlat destructor so the existing scope-exit machinery is the only cleanup path.
 * ============================================================================================
 */

llvm::Function* LLVMBackend::GetOrCreateCxxStructor(const std::string& typeName,
                                                    const CxxClassInfo::Structor& st,
                                                    AbiRecipe& recipeOut)
{
        if (st.linkageName.empty() || st.params.empty()) return nullptr;
        if (!BuildAbiRecipeFromClangPlan(typeName, st.abi, st.ret, st.params, recipeOut))
            return nullptr;
        llvm::FunctionType* fnTy = BuildExternFunctionType(st.ret, st.params, /*varargs*/ false,
                                                           recipeOut);
        if (fnTy == nullptr) return nullptr;
        if (llvm::Function* existing = module->getFunction(st.linkageName))
        {
            if (existing->getFunctionType() != fnTy)
            {
                // Every user-facing name is demangled; the Itanium symbol is not a spelling
                // the user wrote. llvm::demangle returns the input unchanged if it is not one.
                LogError(std::format(
                    "internal: C++ special member '{}' of '{}' was already declared with a "
                    "different signature", llvm::demangle(st.linkageName),
                    DisplayCxxClassName(typeName)));
                return nullptr;
            }
            return existing;
        }
        auto* fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                          st.linkageName, module.get());
        ApplyAbiAttributes(fn, recipeOut);
        return fn;
    }

bool LLVMBackend::CxxConstantDefaultsFrom(const CxxClassInfo::Structor& st, size_t first)
{
        if (st.defaultArgs.size() != st.params.size()) return false;
        for (size_t i = first; i < st.defaultArgs.size(); ++i)
        {
            const std::string& k = st.defaultArgs[i].kind;
            if (k != "int" && k != "bool" && k != "enum" && k != "float" && k != "double"
                && k != "nullptr")
                return false;
        }
        return first < st.params.size();
}

bool LLVMBackend::LinkCInlineDemandBodies()
{
        /*
         * A plain C99 inline the program calls follows clang for the target and opt level:
         * MSVC C inline semantics emit the body (linkonce_odr); elsewhere clang -O0 emits nothing
         * (an external definition must exist), clang -O1+ an available_externally copy. Either
         * body becomes a private copy, so it links exactly as the inlined clang call would.
         */
        const bool msvcInline = module->getTargetTriple().isWindowsMSVCEnvironment();
        std::set<std::string> processed;
        std::set<std::string> directlyUsedPlainInline;
        for (const auto& [name, request] : cInlineBodyRequests_)
            if (!request.isStatic)
                if (llvm::Function* function = module->getFunction(name);
                    function != nullptr && !function->use_empty())
                    directlyUsedPlainInline.insert(name);
        const bool skipDirectPlainInline = !msvcInline && cOptLevel_ == 0;
        while (true)
        {
            std::map<std::string, std::vector<CInlineBodyRequest>> byHeader;
            for (const auto& [name, request] : cInlineBodyRequests_)
            {
                llvm::Function* function = module->getFunction(name);
                if (processed.contains(name)
                    || (skipDirectPlainInline && directlyUsedPlainInline.contains(name))
                    || function == nullptr
                    || !function->isDeclaration() || function->use_empty()) continue;
                // Off MSVC a plain inline used only by address resolves to its external definition
                // (C99, as clang), so it needs no body - and requesting one late would reparse.
                if (!msvcInline && !request.isStatic
                    && std::none_of(function->users().begin(), function->users().end(),
                        [function](const llvm::User* user) {
                            auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                            return call != nullptr && call->getCalledOperand() == function;
                        }))
                    continue;
                std::string groupKey = request.header;
                for (const auto& path : request.headers) groupKey += "\nH" + path;
                for (const auto& define : request.defines) groupKey += "\nD" + define;
                byHeader[groupKey].push_back(request);
            }
            if (byHeader.empty()) return true;

            for (auto& [groupKey, functions] : byHeader)
            {
            (void)groupKey;
            std::sort(functions.begin(), functions.end(), [](const auto& a, const auto& b) {
                return a.name < b.name;
            });
            const std::string& header = functions.front().header;
            const std::vector<std::string>& headers = functions.front().headers;
            const std::string dir = std::filesystem::path(header).parent_path().string();
            const std::vector<std::string>& extraDefines = functions.front().defines;
            std::vector<std::string> args = BuildClangDriverArgs(dir, extraDefines, true, false);
            // -g reaches the bodies too (CodeView on Windows, like CFlat's own); the args fold into
            // the key below, so a -g body and a non-g body never share a c-inline entry.
            if (cDebugInfo_) args.push_back("-g");
            if (cDebugInfo_ && targetWindows_) args.push_back("-gcodeview");
            uint64_t keyHash = 14695981039346656037ULL;
            auto fold = [&keyHash](std::string_view value) {
                for (unsigned char c : value) { keyHash ^= c; keyHash *= 1099511628211ULL; }
                keyHash ^= '|'; keyHash *= 1099511628211ULL;
            };
            fold("c-inline-v9");
            std::vector<std::string> hashFiles;
            if (functions.front().hashFiles) hashFiles = *functions.front().hashFiles;
            if (hashFiles.empty()) hashFiles.push_back(header);
            for (const auto& path : hashFiles)
            {
                uint64_t contentHash = 0;
                if (!HashFileFnv1a(path, contentHash))
                {
                    LogError("clang: cannot hash inline header dependency '" + path + "'");
                    return false;
                }
                fold(path);
                fold(std::to_string(contentHash));
            }
            for (const auto& arg : args) fold(arg);
            std::vector<std::pair<std::string, bool>> wanted;
            for (const auto& request : functions)
            {
                fold(request.name);
                fold(request.isStatic ? "static" : "inline");
                wanted.emplace_back(request.name, request.isStatic);
            }

            const std::string cacheDir = noCache_ ? std::string{} : GetCHeaderCacheDir();
            std::string bitcode;
            std::filesystem::path cachePath;
            if (!cacheDir.empty())
            {
                cachePath = std::filesystem::path(cacheDir) / "c-inline"
                    / (std::format("{:016x}.bc", keyHash));
                std::ifstream in(cachePath, std::ios::binary);
                if (in) bitcode.assign(std::istreambuf_iterator<char>(in), {});
            }
            if (bitcode.empty())
            {
                if (!CountTuParse("C inline bodies", groupKey, header, "demand body emission"))
                    return false;
                std::string error;
                if (!cflat_cinterop::EmitCInlineBodies(args, headers, wanted, bitcode, error))
                {
                    if (!error.starts_with("clang: ")) error = "clang: " + error;
                    LogError(error);
                    return false;
                }
                if (!cachePath.empty())
                {
                    std::error_code ec;
                    std::filesystem::create_directories(cachePath.parent_path(), ec);
                    if (!ec)
                    {
                        std::ofstream out(cachePath, std::ios::binary | std::ios::trunc);
                        if (out) out.write(bitcode.data(), static_cast<std::streamsize>(bitcode.size()));
                    }
                }
            }
            if (bitcode.empty())
            {
                LogError("clang: inline body compilation produced empty bitcode for '" + header + "'");
                return false;
            }
            auto buffer = llvm::MemoryBuffer::getMemBufferCopy(bitcode, "cflat-c-inline-demand");
            auto parsed = llvm::parseBitcodeFile(buffer->getMemBufferRef(), module->getContext());
            if (!parsed)
            {
                LogError("clang: cannot read cached inline body bitcode for '" + header + "'");
                return false;
            }
            (*parsed)->setDataLayout(module->getDataLayout());
            std::map<std::string, std::string> localNames;
            for (const auto& request : functions)
            {
                llvm::Function* body = (*parsed)->getFunction(request.name);
                // No body (gnu_inline, not emitted): the program's declaration stays external.
                if (body == nullptr || body->isDeclaration()) continue;
                // An MSVC C inline (linkonce_odr, comdat) becomes a private copy like the rest:
                // under its own name it collides on COFF with a strong or imported definition.
                if (!request.isStatic && body->hasAvailableExternallyLinkage() && cOptLevel_ == 0
                    && directlyUsedPlainInline.contains(request.name))
                {
                    body->deleteBody();
                    continue;
                }
                uint64_t localHash = 14695981039346656037ULL;
                for (unsigned char c : request.header)
                    { localHash ^= c; localHash *= 1099511628211ULL; }
                const std::string localName = std::format("__cflat_c_inline_{:016x}_{}",
                    localHash, request.name);
                // A plain inline is external: only direct calls take the private copy, its address
                // stays the real symbol so it compares equal across TUs (C11 6.5.9). A static
                // inline is this program's own copy, so every use moves.
                auto isDirectCall = [](const llvm::Use& use) {
                    const auto* call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
                    return call != nullptr && call->isCallee(&use);
                };
                auto redirect = [&](llvm::Function* from, llvm::Function* to) {
                    if (request.isStatic) from->replaceAllUsesWith(to);
                    else from->replaceUsesWithIf(to, isDirectCall);
                };
                bool programTakesAddress = false;
                if (llvm::Function* declaration = module->getFunction(request.name))
                {
                    auto* localDeclaration = llvm::Function::Create(
                        declaration->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                        llvm::Twine(localName), module.get());
                    localDeclaration->setCallingConv(declaration->getCallingConv());
                    redirect(declaration, localDeclaration);
                    if (declaration->use_empty() && declaration->isDeclaration())
                        declaration->eraseFromParent();
                    else programTakesAddress = !declaration->use_empty();
                }
                if (!request.isStatic)
                {
                    // Address uses inside the bodies bind the real symbol too.
                    const bool msvcComdatBody = body->hasLinkOnceLinkage();
                    auto* external = llvm::Function::Create(body->getFunctionType(),
                        llvm::GlobalValue::ExternalLinkage, "", parsed->get());
                    external->setCallingConv(body->getCallingConv());
                    body->replaceUsesWithIf(external, [&](const llvm::Use& use) {
                        return !isDirectCall(use);
                    });
                    body->setName(localName);
                    if (external->use_empty() && !programTakesAddress)
                        external->eraseFromParent();
                    else if (!msvcComdatBody)
                        external->setName(request.name);
                    else
                    {
                        // MSVC C inline semantics: no TU holds an external definition, every TU
                        // emits a linkonce_odr comdat copy and the linker keeps one, so the real
                        // name stays that comdat body here too (clang-cl's shape) and the
                        // address links and compares equal across TUs.
                        llvm::ValueToValueMapTy valueMap;
                        llvm::Function* comdatBody = llvm::CloneFunction(body, valueMap);
                        external->replaceAllUsesWith(comdatBody);
                        external->eraseFromParent();
                        comdatBody->setName(request.name);
                        comdatBody->setLinkage(llvm::GlobalValue::LinkOnceODRLinkage);
                        comdatBody->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                        llvm::Comdat* comdat = (*parsed)->getOrInsertComdat(request.name);
                        comdat->setSelectionKind(llvm::Comdat::Any);
                        comdatBody->setComdat(comdat);
                    }
                }
                body->setName(localName);
                body->setLinkage(llvm::GlobalValue::ExternalLinkage);
                body->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
                body->setComdat(nullptr);
                localNames.emplace(request.name, localName);
            }
            llvm::Linker linker(*module);
            if (linker.linkInModule(std::move(*parsed)))
            {
                LogError("clang: cannot link inline bodies from '" + header + "'");
                return false;
            }
            for (const auto& [name, localName] : localNames)
            {
                llvm::Function* body = module->getFunction(localName);
                (void)name;
                if (body != nullptr) body->setLinkage(llvm::GlobalValue::InternalLinkage);
            }
            for (const auto& request : functions) processed.insert(request.name);
            }
        }
}

