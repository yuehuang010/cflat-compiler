#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <memory>
#include <thread>
#include <fstream>
#include <iterator>
#include <string_view>
#include <llvm/Demangle/Demangle.h>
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

// The referent of a ranked reference spelling ("unsigned &&", "long const &") for a list-init check.
static std::string RankedReferentSpelling(const std::string& spelling)
{
        const size_t amp = spelling.find(" &");
        return amp == std::string::npos ? spelling : spelling.substr(0, amp);
}

// The C++ type a ranked constructor parameter is cast to. An imported unscoped enum keeps its own
// name: CxxSpellingForCflatType spells it as the backing integer, which re-ranks another overload.
bool LLVMBackend::RankedCxxParameterBaseSpelling(const TypeAndValue& parameter, std::string& spelling) const
{
        if (!parameter.IsScopedEnum && enumPromotedTypes_.count(parameter.TypeName) != 0)
        {
            // An unnamed enum's key is no C++ name: spell it by its alias or decltype(enumerator).
            if (std::string unnamed = CxxUnnamedEnumTypeSpelling(parameter.TypeName); !unnamed.empty())
            {
                spelling = std::move(unnamed);
                return true;
            }
            spelling = parameter.TypeName;
            for (size_t pos = 0; (pos = spelling.find('.', pos)) != std::string::npos; pos += 2)
                spelling.replace(pos, 1, "::");
            return true;
        }
        return CxxSpellingForCflatType(parameter.TypeName, spelling);
}

// The memory an argument's value is loaded from (an enumerator's global, or the object itself).
static const llvm::Value* EnumArgumentSource(const LLVMBackend::NamedVariable& arg)
{
        if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary)) return load->getPointerOperand();
        return arg.Storage;
}

// The non-template constructor a paren brace call is shaped on (exact arity first), or null.
static const cflat_cinterop::RawCxxMember* SelectCxxBraceMemberShape(
        const std::vector<cflat_cinterop::RawCxxMember>& members, size_t argumentCount,
        const std::vector<LLVMBackend::CxxBraceArgument>& braceArguments)
{
        const cflat_cinterop::RawCxxMember* selected = nullptr;
        for (const auto& member : members)
        {
            const bool trailingPack = !member.paramTypes.empty()
                && member.paramTypes.back().ends_with("...");
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                || (member.paramTypes.size() < argumentCount + 1 && !trailingPack))
                continue;
            bool fits = true;
            for (const auto& brace : braceArguments)
                if (brace.parameterIndex + 1 >= member.paramTypes.size()) { fits = false; break; }
            if (!fits) continue;
            if (selected == nullptr || member.paramTypes.size() == argumentCount + 1)
            {
                selected = &member;
                if (member.paramTypes.size() == argumentCount + 1) break;
            }
        }
        return selected;
}

// A constructor template whose parameters take the call's arguments and braces (entry 0 is `this`).
static bool CxxBraceTemplateFits(const cflat_cinterop::RawCxxCtorTemplate& ctor, size_t argumentCount,
        const std::vector<LLVMBackend::CxxBraceArgument>& braceArguments)
{
        if (ctor.isDeleted) return false;
        const bool trailingPack = !ctor.paramTypes.empty() && ctor.paramTypes.back().ends_with("...");
        if (ctor.paramTypes.size() + 1 < argumentCount + 1 && !trailingPack) return false;
        for (const auto& brace : braceArguments)
            if (brace.parameterIndex + 1 >= ctor.paramTypes.size() + 1) return false;
        return true;
}

static bool CxxCtorTemplateDeducesOpaquePointer(
        const cflat_cinterop::RawCxxCtorTemplate& ctor, size_t argumentCount,
        size_t parameterIndex, size_t argumentIndex, const LLVMBackend::NamedVariable& argument,
        bool copyListInit,
        const std::vector<size_t>& argumentParameterIndices,
        const std::vector<bool>& opaquePointerArguments,
        const std::vector<LLVMBackend::TypeAndValue>& argumentTypes,
        const std::vector<std::string>& opaquePointerTypeNames)
{
        if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
            || (copyListInit && ctor.isExplicit) || !argument.TypeAndValue.Pointer
            || ctor.hasConstraint || ctor.hasRequiredOtherTemplateParameter)
            return false;
        size_t packIndex = ctor.paramTypes.size();
        if (ctor.hasParameterPack)
        {
            for (size_t i = 0; i < ctor.paramTypes.size(); ++i)
                if (ctor.paramTypes[i].ends_with("...")) { packIndex = i; break; }
            if (packIndex == ctor.paramTypes.size() || packIndex + 1 != ctor.paramTypes.size()) return false;
        }
        const size_t fixedCount = ctor.hasParameterPack ? packIndex : ctor.paramTypes.size();
        if (argumentCount > fixedCount && !ctor.hasParameterPack && !ctor.variadic) return false;
        if (argumentCount < fixedCount)
            for (size_t i = argumentCount; i < fixedCount; ++i)
                if (i >= ctor.defaulted.size() || ctor.defaulted[i] == 0) return false;
        if (ctor.paramTypes.empty()) return false;
        if (!ctor.hasParameterPack && parameterIndex >= ctor.paramTypes.size()) return false;
        if (ctor.hasParameterPack && parameterIndex >= packIndex && packIndex >= ctor.paramTypes.size())
            return false;
        const size_t patternIndex = ctor.hasParameterPack && parameterIndex >= packIndex
            ? packIndex : parameterIndex;
        std::string pattern;
        for (char c : ctor.paramTypes[patternIndex])
            if (!std::isspace(static_cast<unsigned char>(c))) pattern += c;
        if (pattern.ends_with("...")) pattern.resize(pattern.size() - 3);

        if (ctor.hasParameterPack || ctor.variadic || ctor.templateTypeParamNames.empty()
            || ctor.templateTypeParamDefaulted.size() != ctor.templateTypeParamNames.size()
            || ctor.paramTemplateTypeUses.size() != ctor.paramTypes.size())
            return false;
        for (const auto& uses : ctor.paramTemplateTypeUses)
            if (uses.size() != ctor.templateTypeParamNames.size()) return false;
        std::vector<std::string> typeParameters;
        size_t deducedTypeParameterIndex = ctor.templateTypeParamNames.size();
        for (size_t typeIndex = 0; typeIndex < ctor.templateTypeParamNames.size(); ++typeIndex)
        {
            const bool usedInParameter = std::any_of(ctor.paramTemplateTypeUses.begin(),
                ctor.paramTemplateTypeUses.end(), [&](const std::vector<uint8_t>& uses) {
                    return uses[typeIndex] != 0;
                });
            if (!usedInParameter)
            {
                if (!ctor.templateTypeParamDefaulted[typeIndex]) return false;
                continue;
            }
            if (ctor.templateTypeParamNames[typeIndex].empty()) return false;
            deducedTypeParameterIndex = typeIndex;
            typeParameters.push_back(ctor.templateTypeParamNames[typeIndex]);
        }
        if (typeParameters.size() != 1) return false;
        if (argumentIndex >= argumentTypes.size() || argumentIndex >= opaquePointerTypeNames.size())
            return false;
        const auto sameOpaquePointeeType = [&](size_t otherIndex) {
            if (otherIndex >= argumentTypes.size() || otherIndex >= opaquePointerTypeNames.size())
                return false;
            const auto& first = argumentTypes[argumentIndex];
            const auto& other = argumentTypes[otherIndex];
            return opaquePointerTypeNames[argumentIndex] == opaquePointerTypeNames[otherIndex]
                && first.ValuePointerDepth() == other.ValuePointerDepth()
                && first.PointeeConstMask() == other.PointeeConstMask();
        };
        const std::string& name = typeParameters.front();
        for (size_t other = 0; other < ctor.paramTypes.size(); ++other)
        {
            if (other == patternIndex || !ctor.paramTemplateTypeUses[other][deducedTypeParameterIndex])
                continue;
            for (size_t otherArgumentIndex = 0;
                 otherArgumentIndex < argumentParameterIndices.size(); ++otherArgumentIndex)
                if (argumentParameterIndices[otherArgumentIndex] == other
                    && (!opaquePointerArguments[otherArgumentIndex]
                        || !sameOpaquePointeeType(otherArgumentIndex)))
                    return false;
        }
        {
            for (size_t at = pattern.find(name); at != std::string::npos; at = pattern.find(name, at + 1))
            {
                const auto identifier = [](char c) {
                    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                };
                if ((at != 0 && identifier(pattern[at - 1]))
                    || (at + name.size() < pattern.size() && identifier(pattern[at + name.size()])))
                    continue;
                std::string remainder = pattern;
                remainder.erase(at, name.size());
                for (const std::string_view qualifier : { "const", "volatile", "restrict", "__restrict__" })
                    for (size_t q = 0; (q = remainder.find(qualifier, q)) != std::string::npos; )
                    {
                        const size_t qEnd = q + qualifier.size();
                        if ((q != 0 && identifier(remainder[q - 1]))
                            || (qEnd < remainder.size() && identifier(remainder[qEnd])))
                        { q = qEnd; continue; }
                        remainder.erase(q, qualifier.size());
                    }
                if (!std::all_of(remainder.begin(), remainder.end(), [](char c) {
                        return c == '*' || c == '&'; }))
                    continue;
                const size_t stars = static_cast<size_t>(std::count(pattern.begin(), pattern.end(), '*'));
                if (stars > argument.TypeAndValue.ValuePointerDepth()) continue;
                const size_t ref = pattern.find('&');
                const bool rvalue = argument.IsRvalue || argument.IsExplicitMove;
                const bool topConst = pattern.rfind("const") != std::string::npos
                    && (pattern.rfind('*') == std::string::npos
                        || pattern.rfind("const") > pattern.rfind('*'));
                const bool rvalueRef = pattern.find("&&") != std::string::npos;
                if (rvalueRef && !rvalue && !(stars == 0 && remainder == "&&" && !topConst)) continue;
                if (ref != std::string::npos && !rvalueRef && rvalue && !topConst) continue;
                return true;
            }
        }
        return false;
}

// FWDTPL: a viable constructor template is ranked by clang beside fitting non-template constructors,
// so the arguments are spelled from their own types and clang decides (exact template beats a promotion).
bool LLVMBackend::CxxBraceCtorUsesTemplateShape(
        const std::string& typeName, size_t argumentCount,
        const std::vector<CxxBraceArgument>& braceArguments) const
{
        const auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end() || braceArguments.empty()) return false;
        return std::any_of(record->second.ctorTemplates.begin(), record->second.ctorTemplates.end(),
            [&](const cflat_cinterop::RawCxxCtorTemplate& ctor)
            { return CxxBraceTemplateFits(ctor, argumentCount, braceArguments); });
}

bool LLVMBackend::RequestCxxBraceConstructor(
        const std::string& typeName, std::vector<NamedVariable>& arguments,
        std::vector<CxxBraceArgument>& braceArguments, std::string& wrapperName,
        std::string& error, bool ownConstChecked)
{
        error.clear();
        wrapperName.clear();
        if (braceArguments.empty()) return false;
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;

        const auto pinnedMembers = record->second.members; // a nested request may store the record again
        const cflat_cinterop::RawCxxMember* selected = SelectCxxBraceMemberShape(
            pinnedMembers, arguments.size(), braceArguments);
        // FWDBR: with no non-template constructor fitting, a constructor template (`T&&`, by-value `T`
        // or `const T&`) is the shape; arguments keep their category (KMPAREN) and clang picks it.
        // FWDTPL: a fitting template also counts when non-templates fit; `templateFits` spells the arguments.
        cflat_cinterop::RawCxxMember templateShape;
        bool templateFits = false;
        for (const auto& ctor : record->second.ctorTemplates)
        {
            if (!CxxBraceTemplateFits(ctor, arguments.size(), braceArguments)) continue;
            // Entry 0 is `this`, as in a member's parameter list.
            templateShape = cflat_cinterop::RawCxxMember();
            templateShape.kind = cflat_cinterop::RawCxxMember::Constructor;
            templateShape.paramTypes.push_back(typeName);
            templateShape.paramTypes.insert(templateShape.paramTypes.end(),
                ctor.paramTypes.begin(), ctor.paramTypes.end());
            templateFits = true;
            if (selected == nullptr) selected = &templateShape;
            break;
        }
        if (selected == nullptr) return false;

        std::string ownerSpelling;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            error = "the C++ class type is not registered";
            return false;
        }
        auto braceForArgument = [&](size_t index) -> const CxxBraceArgument* {
            for (const auto& brace : braceArguments)
                if (brace.argumentIndex == index) return &brace;
            return nullptr;
        };
        std::vector<NamedVariable> cvCheckArguments = arguments;
        bool canCheckConstScalarBinding = true;
        for (size_t i = 0; i < cvCheckArguments.size(); ++i)
            if (const CxxBraceArgument* brace = braceForArgument(i); brace != nullptr)
            {
                if (brace->elements.size() != 1 || brace->hasCxxClassElements)
                {
                    canCheckConstScalarBinding = false;
                    break;
                }
                cvCheckArguments[i] = brace->elements.front();
                if (cvCheckArguments[i].CxxLvalueKind == 0 || cvCheckArguments[i].CxxLvalueKind == 3)
                    continue;
                cvCheckArguments[i].IsRvalue = false;
                cvCheckArguments[i].TypeAndValue.IsAlias = true;
            }
        if (canCheckConstScalarBinding)
            if (const std::string cvError = CxxCtorConstScalarReferenceError(
                    typeName, cvCheckArguments, /*allowExplicit*/ true, /*listInit*/ true);
                !cvError.empty())
            {
                error = cvError;
                return false;
            }
        std::vector<TypeAndValue> argumentTypes;
        argumentTypes.reserve(arguments.size());
        for (const auto& argument : arguments) argumentTypes.push_back(argument.TypeAndValue);
        const bool scalarReferenceSet = CxxCtorSetRankedByCflat(
            typeName, argumentTypes, &arguments);
        // FWDTPL (b): an imported unscoped enum argument is spelled by its own type, so clang's exact
        // enum overload beats the integral promotion the selected (first-fitting) overload would take.
        bool importedEnumArgument = false;
        for (const auto& argument : arguments)
            importedEnumArgument = importedEnumArgument || (!argument.TypeAndValue.IsScopedEnum
                && enumPromotedTypes_.count(argument.TypeAndValue.TypeName) != 0);
        const bool forwardingCtor = CxxRecordHasForwardingCtorTemplate(typeName)
            || templateFits || importedEnumArgument;
        std::string selectedWhy;
        const auto* rankedConstructor = scalarReferenceSet
            ? SelectCxxConstructor(typeName, argumentTypes, selectedWhy, true, &arguments)
            : nullptr;
        auto rankedParameterSpelling = [&](size_t index, std::string& spelling) {
            if (rankedConstructor == nullptr || index + 1 >= rankedConstructor->params.size())
                return false;
            const TypeAndValue& parameter = rankedConstructor->params[index + 1];
            if (!RankedCxxParameterBaseSpelling(parameter, spelling)) return false;
            if (parameter.Pointer && !parameter.ElemPointer)
            {
                if (parameter.CxxConstRef()) spelling += " const &";
                else if (parameter.IsRvalueRef) spelling += " &&";
                else if (parameter.IsAlias) spelling += " &";
                else spelling += " *";
            }
            return true;
        };
        std::vector<std::string> parameterSpellings{ ownerSpelling + " *" };
        std::vector<std::string> callArguments;
        // Template-list-backed braces keep their original `{..}` spelling here, so the viability
        // check sees the complete original call (every argument, every brace position).
        std::vector<std::pair<size_t, std::string>> originalBraceSpellings;
        std::string wrapperBodyPrefix;
        std::string selectorSource;
        std::map<size_t, bool> selectorElements;
        bool wrapperNeedsInitializerList = false;
        // A braced list whose object a constructor can keep a view of (an initializer_list or an
        // array reference) is backed by a CALLER-frame array, as C++ keeps it to the end of the
        // caller's full-expression; a thunk-local array would dangle once the thunk returns.
        struct BackedBrace
        {
            size_t argumentIndex = 0;
            size_t flatIndex = 0;
            std::string element;
        };
        std::vector<BackedBrace> backedBraces;
        // Class-element lists the caller already built in its own frame, in source order.
        std::vector<BackedBrace> preconstructedBraces;
        // Which braced arguments are backed, and as what: an initializer_list candidate outranks
        // an array for a braced list ([over.ics.list]), so arrays count only without one.
        std::map<size_t, bool> backedList;
        std::set<size_t> templateListBackedBraces;
        auto scalarElement = [&](const std::string& element) { return IsCxxScalarOrBoolBraceElement(element); };
        // The parameter as a selector declares it (an array's extent is the list's own count, a
        // deduced `N` included); empty when it cannot take the backed list of that kind.
        auto backedParameter = [&](const std::string& parameter, size_t count, bool list) {
            std::string element;
            std::string extent;
            if (list)
                return CxxBraceContainerKindOf(parameter) == CxxBraceContainerKind::InitializerList
                    && scalarElement(CxxBraceTargetElementSpelling(parameter))
                    ? parameter : std::string();
            if (!CxxArrayReferenceParameter(parameter, element, extent) || !scalarElement(element))
                return std::string();
            if (!extent.empty() && std::all_of(extent.begin(), extent.end(),
                    [](char c) { return std::isdigit((unsigned char)c) != 0; })
                && std::stoull(extent) != count)
                return std::string();
            return parameter.substr(0, parameter.rfind('[')) + "[" + std::to_string(count) + "]";
        };
        auto fitsArity = [&](const cflat_cinterop::RawCxxMember& member) {
            const bool trailingPack = !member.paramTypes.empty()
                && member.paramTypes.back().ends_with("...");
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                || (member.paramTypes.size() < arguments.size() + 1 && !trailingPack))
                return false;
            // A trailing parameter pack left without arguments is empty, as in C++.
            for (size_t n = arguments.size() + 1; n < member.paramTypes.size(); ++n)
                if ((n >= member.defaultArgs.size() || member.defaultArgs[n].kind.empty())
                    && !(n + 1 == member.paramTypes.size() && trailingPack))
                    return false;
            return true;
        };
        for (const auto& brace : braceArguments)
        {
            if (brace.hasCxxClassElements || brace.elements.empty()) continue;
            bool anyList = false;
            bool anyArray = false;
            for (const auto& member : Pin(record->second.members))
            {
                if (!fitsArity(member)) continue;
                const std::string& parameter = member.paramTypes[brace.argumentIndex + 1];
                anyList = anyList || !backedParameter(parameter, brace.elements.size(), true).empty();
                anyArray = anyArray || !backedParameter(parameter, brace.elements.size(), false).empty();
            }
            if (anyList || anyArray) backedList[brace.argumentIndex] = anyList;
        }
        // Every constructor that can take the backed lists, by its FULL parameter list: which one
        // clang picks depends on the other arguments too.
        struct SelectorCandidate
        {
            std::vector<std::string> params;   // positions 0.. (after `this`), defaults included
            size_t required = 0;
            // A constructor template's own type / non-type parameters (`type-parameter-D-I`,
            // `value-parameter-D-I` in clang's spelling), mirrored as template parameters of the
            // selector overload; templateDeclarators holds each one's `class` / `auto` form.
            std::vector<std::string> templateParams;
            std::vector<std::string> templateDeclarators;
            // A template parameter only a DEFAULT argument names: C++ never deduces it there,
            // so the candidate is not viable.
            bool undeducible = false;
        };
        std::vector<SelectorCandidate> selectorCandidates;
        std::string selectorNs;
        if (!backedList.empty())
        {
            std::set<std::string> seen;
            for (const auto& member : Pin(record->second.members))
            {
                if (!fitsArity(member)) continue;
                SelectorCandidate candidate;
                candidate.required = arguments.size();
                bool viable = true;
                std::string key;
                std::set<std::string> deduced;
                for (size_t n = 1; n < member.paramTypes.size() && viable; ++n)
                {
                    std::string parameter = member.paramTypes[n];
                    if (parameter.ends_with("..."))
                    {
                        if (n > arguments.size()) break;
                        std::string packPattern = parameter.substr(0, parameter.size() - 3);
                        auto templateParamsIn = [](const std::string& text) {
                            std::vector<std::pair<std::string, bool>> found;   // spelling, non-type
                            for (const bool value : { false, true })
                            {
                                const std::string_view prefix = value ? "value-parameter-" : "type-parameter-";
                                for (size_t at = text.find(prefix); at != std::string::npos;
                                     at = text.find(prefix, at + 1))
                                {
                                    size_t end = at + prefix.size();
                                    while (end < text.size()
                                           && (std::isdigit((unsigned char)text[end]) != 0 || text[end] == '-'))
                                        ++end;
                                    found.emplace_back(text.substr(at, end - at), value);
                                }
                            }
                            return found;
                        };
                        // The pack's own parameter: named by the pattern, by no other parameter.
                        // Exactly one is mirrored per element; any other shape is refused.
                        std::set<std::string> outside;
                        for (size_t other = 1; other < member.paramTypes.size(); ++other)
                            if (other != n)
                                for (const auto& [name, value] : templateParamsIn(member.paramTypes[other]))
                                    outside.insert(name);
                        std::string packOwn;
                        bool packOwnValue = false;
                        bool packOwnUnique = true;
                        for (const auto& [name, value] : templateParamsIn(packPattern))
                        {
                            if (outside.count(name) != 0 || name == packOwn) continue;
                            packOwnUnique = packOwnUnique && packOwn.empty();
                            packOwn = name;
                            packOwnValue = value;
                        }
                        if (packOwn.empty() || !packOwnUnique)
                        {
                            error = std::format("a C++ constructor of '{}' passes an argument into a "
                                                "parameter pack beside its brace-list constructors; "
                                                "CFlat cannot rank that call",
                                                DisplayCxxClassName(typeName));
                            return false;
                        }
                        for (size_t packed = n - 1; packed < arguments.size(); ++packed)
                        {
                            const std::string name = "packarg_" + std::to_string(packed);
                            candidate.templateParams.push_back(name);
                            candidate.templateDeclarators.push_back((packOwnValue ? "auto " : "class ") + name);
                            // The pack's own parameter becomes this element's; every other one
                            // takes the shared rename of the non-pack parameters.
                            std::string expanded;
                            const std::vector<std::pair<std::string, bool>> names = templateParamsIn(packPattern);
                            for (size_t at = 0; at < packPattern.size();)
                            {
                                bool replaced = false;
                                for (const auto& [other, value] : names)
                                {
                                    if (packPattern.compare(at, other.size(), other) != 0) continue;
                                    const size_t after = at + other.size();
                                    if (after < packPattern.size()
                                        && (std::isdigit((unsigned char)packPattern[after]) != 0
                                            || packPattern[after] == '-'))
                                        continue;
                                    if (other == packOwn) expanded += name;
                                    else
                                    {
                                        std::string shared = (value ? "vp" : "tp")
                                            + other.substr(std::string_view(value ? "value-parameter" : "type-parameter").size());
                                        std::replace(shared.begin(), shared.end(), '-', '_');
                                        expanded += shared;
                                        if (std::find(candidate.templateParams.begin(),
                                                      candidate.templateParams.end(), shared)
                                            == candidate.templateParams.end())
                                        {
                                            candidate.templateParams.push_back(shared);
                                            candidate.templateDeclarators.push_back((value ? "auto " : "class ") + shared);
                                        }
                                    }
                                    at = after;
                                    replaced = true;
                                    break;
                                }
                                if (!replaced) expanded += packPattern[at++];
                            }
                            candidate.params.push_back(expanded);
                            key += expanded + "|";
                        }
                        if (!viable) break;
                        break;
                    }
                    if (auto kind = backedList.find(n - 1); kind != backedList.end())
                    {
                        auto brace = std::find_if(braceArguments.begin(), braceArguments.end(),
                            [&](const CxxBraceArgument& b) { return b.argumentIndex == n - 1; });
                        parameter = backedParameter(parameter, brace->elements.size(), kind->second);
                        viable = !parameter.empty();
                    }
                    for (const bool value : { false, true })
                    {
                        const std::string prefix = value ? "value-parameter-" : "type-parameter-";
                        for (size_t at = parameter.find(prefix); at != std::string::npos;
                             at = parameter.find(prefix, at))
                        {
                            size_t end = at + prefix.size();
                            while (end < parameter.size()
                                   && (std::isdigit((unsigned char)parameter[end]) != 0
                                       || parameter[end] == '-'))
                                ++end;
                            std::string name = (value ? "vp" : "tp")
                                + parameter.substr(at + prefix.size() - 1, end - at - prefix.size() + 1);
                            std::replace(name.begin(), name.end(), '-', '_');
                            parameter.replace(at, end - at, name);
                            if (std::find(candidate.templateParams.begin(),
                                          candidate.templateParams.end(), name)
                                == candidate.templateParams.end())
                            {
                                candidate.templateParams.push_back(name);
                                candidate.templateDeclarators.push_back(
                                    (value ? "auto " : "class ") + name);
                            }
                            if (n <= arguments.size()) deduced.insert(name);
                            else if (deduced.count(name) == 0) candidate.undeducible = true;
                            at += name.size();
                        }
                    }
                    candidate.params.push_back(parameter);
                    key += parameter + "|";
                }
                if (viable && seen.insert(key).second) selectorCandidates.push_back(std::move(candidate));
            }
            if (selectorCandidates.empty()) backedList.clear();
            if (!selectorCandidates.empty()
                && std::all_of(selectorCandidates.begin(), selectorCandidates.end(),
                               [](const SelectorCandidate& c) { return c.undeducible; }))
            {
                error = std::format("no C++ constructor of '{}' accepts this brace list: a "
                                    "template parameter named only by a default argument is "
                                    "never deduced", DisplayCxxClassName(typeName));
                return false;
            }
        }
        // A lone constructor template still needs clang to deduce its parameters.
        const bool useSelector = selectorCandidates.size() > 1
            || (!selectorCandidates.empty() && !selectorCandidates.front().templateParams.empty());
        if (useSelector)
        {
            // Several constructors can take the lists: clang ranks the COMPLETE call against a
            // mirror of them, each returning its own parameter types (constants stay constants,
            // so narrowing reads as at the source).
            // KTPAR: a CFlat record pointer ranks as `void *` only when no candidate is a template
            // (a template deduces T = void from it, where clang deduces T = the record).
            const bool opaqueRankingOk = std::all_of(selectorCandidates.begin(), selectorCandidates.end(),
                [](const SelectorCandidate& c) { return c.templateParams.empty(); });
            std::string callText;
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                std::string one;
                if (auto brace = braceForArgument(i); brace != nullptr)
                {
                    std::vector<std::string> candidateElements;
                    for (const auto& candidate : selectorCandidates)
                    {
                        std::string element;
                        std::string extent;
                        if (!CxxArrayReferenceParameter(candidate.params[i], element, extent))
                            element = CxxBraceTargetElementSpelling(candidate.params[i]);
                        candidateElements.push_back(element);
                    }
                    one = "{";
                    for (size_t e = 0; e < brace->elements.size(); ++e)
                    {
                        // NESTAGG: a nested flat list ranks as its own mirror brace of leaves.
                        const NamedVariable& source = brace->elements[e];
                        std::string element;
                        if (source.IsCxxDirectConstruction && source.CxxDirectConstructionUsesBraces)
                        {
                            bool leavesOk = true;
                            element = "{";
                            for (size_t leaf = 0; leaf < source.RareFields.get().CxxDirectConstructionArguments.size(); ++leaf)
                            {
                                const std::string spelled = CxxBraceSelectorElement(
                                    source.RareFields.get().CxxDirectConstructionArguments[leaf], candidateElements);
                                if (spelled.empty()) { leavesOk = false; break; }
                                element += (leaf != 0 ? ", " : "") + spelled;
                            }
                            element = leavesOk ? element + "}" : std::string();
                        }
                        else element = CxxBraceSelectorElement(source, candidateElements);
                        if (element.empty())
                        {
                            error = "brace arguments must contain scalar values of one type";
                            return false;
                        }
                        one += (e != 0 ? ", " : "") + element;
                    }
                    one += "}";
                }
                else
                {
                    std::vector<std::string> candidateTypes;
                    candidateTypes.reserve(candidateTypes.size() + selectorCandidates.size());
                    for (const auto& candidate : selectorCandidates)
                        candidateTypes.push_back(TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i])));
                    const NamedVariable& arg = arguments[i];
                    one = CxxBraceSelectorElement(arg, candidateTypes);
                    const bool referencePack = std::any_of(selectorCandidates.begin(),
                        selectorCandidates.end(), [&](const SelectorCandidate& candidate) {
                            return i < candidate.params.size()
                                && candidate.params[i].find('&') != std::string::npos;
                        });
                    // A `T&&` / `T&` pack deduces from the category: a class needs a designator
                    // or a `T&` call, a scalar positive lvalue proof (an enumerator is a prvalue).
                    const bool classArgument = !arg.TypeAndValue.Pointer
                        && IsCxxRecord(arg.TypeAndValue.TypeName);
                    const bool lvalueArgument = classArgument
                        ? !arg.IsExplicitMove && (arg.CxxLvalueKind == 1
                                                  || (arg.CxxLvalueKind == 2 && !arg.IsRvalue))
                        : IsProvenCxxScalarLvalue(arg);
                    // An imported enum lvalue with a matching `E&` candidate takes the enum branch below.
                    auto enumLvalueCandidate = [&]() {
                        if (!referencePack || arg.TypeAndValue.Pointer || arg.CxxLvalueKind != 1
                            || arg.IsRvalue || arg.IsExplicitMove
                            || IsImportedEnumeratorStorage(EnumArgumentSource(arg)))
                            return false;
                        const std::string enumKey = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
                        if (enumKey.empty()) return false;
                        for (const auto& candidate : selectorCandidates)
                        {
                            if (i >= candidate.params.size()) continue;
                            TypeAndValue candidateType;
                            if (MapCTypeToTypeAndValue(TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i])),
                                    candidateType, true)
                                && !candidateType.Pointer && ResolveEnumTypeName(candidateType.TypeName) == enumKey)
                                return true;
                        }
                        return false;
                    };
                    // FWDBR r4: a moved const scalar is a const xvalue (`const T &&`); a mutable one is not.
                    if (referencePack && IsCxxMovedConstScalarObject(arg))
                    {
                        std::string sourceSpelling;
                        // CSENUM: an enum has no CFlat-to-C++ spelling of its own when unscoped; take the
                        // candidate constructor's parameter spelling for the same enum (as enumerators do).
                        const std::string enumKey = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
                        if (!enumKey.empty())
                        {
                            for (const auto& candidate : selectorCandidates)
                            {
                                if (i >= candidate.params.size()) break;
                                std::string candidateBase = TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i]));
                                TypeAndValue candidateType;
                                if (MapCTypeToTypeAndValue(candidateBase, candidateType, true)
                                    && !candidateType.Pointer && ResolveEnumTypeName(candidateType.TypeName) == enumKey)
                                {
                                    one = "declval<const " + candidateBase + ">()";
                                    break;
                                }
                            }
                        }
                        else if (CxxSpellingForCflatType(CxxBraceElementIdentity(arg), sourceSpelling))
                            one = "declval<const " + sourceSpelling + ">()";
                    }
                    // ENUMMV: a moved mutable unscoped enum is an xvalue of its own enum (clang), not its backing.
                    else if (referencePack && arg.IsExplicitMove && !arg.TypeAndValue.Pointer
                             && !arg.TypeAndValue.IsConstObject() && !IsCxxRecord(arg.TypeAndValue.TypeName)
                             && !ResolveEnumTypeName(arg.TypeAndValue.TypeName).empty())
                    {
                        const std::string enumKey = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
                        for (const auto& candidate : selectorCandidates)
                        {
                            if (i >= candidate.params.size()) break;
                            std::string candidateBase = TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i]));
                            TypeAndValue candidateType;
                            if (MapCTypeToTypeAndValue(candidateBase, candidateType, true)
                                && !candidateType.Pointer && ResolveEnumTypeName(candidateType.TypeName) == enumKey)
                            {
                                one = "declval<" + candidateBase + " &&>()";
                                break;
                            }
                        }
                    }
                    else if (referencePack && lvalueArgument && !arg.TypeAndValue.Pointer && !enumLvalueCandidate())
                    {
                        // A const scalar lvalue ties a `const T&` ctor, never a mutable `T&` (ENUMLV r2).
                        const bool constScalar = arg.TypeAndValue.IsConstObject();
                        std::string sourceSpelling;
                        const std::string identity = CxxBraceElementIdentity(arg);
                        if (CxxSpellingForCflatType(identity, sourceSpelling))
                            one = "declval<" + std::string(constScalar ? "const " : "")
                                + sourceSpelling + " &>()";
                    }
                    else if (referencePack && classArgument)
                    {
                        std::string sourceSpelling;
                        if (CxxSpellingForCflatType(arg.TypeAndValue.TypeName, sourceSpelling))
                            one = "declval<" + sourceSpelling + ">()";
                    }
                    // An imported enum lvalue binds a `E&` candidate as itself, not as its backing integer.
                    // An enumerator is a prvalue: its value loads from the enumerator global, not an object.
                    else if (referencePack && !arg.TypeAndValue.Pointer
                             && arg.CxxLvalueKind == 1 && !arg.IsRvalue && !arg.IsExplicitMove
                             && !IsImportedEnumeratorStorage(EnumArgumentSource(arg)))
                    {
                        const std::string enumKey = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
                        // The candidate's own `E&` parameter spells the enum (CxxSpellingForCflatType gives its backing).
                        for (const auto& candidate : selectorCandidates)
                        {
                            if (i >= candidate.params.size() || enumKey.empty()) break;
                            std::string candidateBase = TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i]));
                            TypeAndValue candidateType;
                            if (MapCTypeToTypeAndValue(candidateBase, candidateType, true)
                                && !candidateType.Pointer && ResolveEnumTypeName(candidateType.TypeName) == enumKey)
                            {
                                // A const enum lvalue ties a `const E&` ctor only (ENUMLV r3).
                                one = "declval<" + std::string(arg.TypeAndValue.IsConstObject() ? "const " : "")
                                    + candidateBase + " &>()";
                                break;
                            }
                        }
                    }
                    // An enumerator is a prvalue: spell it as the candidate's own enum type, never `E&`.
                    if (referencePack && !arg.TypeAndValue.Pointer
                        && IsImportedEnumeratorStorage(EnumArgumentSource(arg)))
                    {
                        const std::string enumKey = ResolveEnumTypeName(arg.TypeAndValue.TypeName);
                        for (const auto& candidate : selectorCandidates)
                        {
                            if (i >= candidate.params.size() || enumKey.empty()) break;
                            std::string candidateBase = TrimCxxBraceType(StripCxxRefAndCv(candidate.params[i]));
                            TypeAndValue candidateType;
                            if (MapCTypeToTypeAndValue(candidateBase, candidateType, true)
                                && !candidateType.Pointer && ResolveEnumTypeName(candidateType.TypeName) == enumKey)
                            {
                                one = "declval<" + candidateBase + ">()";
                                break;
                            }
                        }
                    }
                    if (IsNullPointerConstantArgument(arg, true))
                    {
                        if (arg.IsCxxMacroGlobal && !arg.CallerName.empty())
                            one = arg.CallerName;
                        else if (std::string zero = CxxZeroLiteralSpelling(arg.LiteralIdentity);
                                 !zero.empty())
                            one = zero;
                    }
                    std::string spelling;
                    llvm::Type* argumentValueType = arg.Primary != nullptr ? arg.Primary->getType()
                                                                              : arg.BaseType;
                    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                    // A string literal ranks as the `const char[N]` lvalue it is in C++.
                    if (one.empty() && constant != nullptr && IsStringLiteralConstant(constant))
                        one = "declval<const char (&)["
                            + std::to_string(stringLiteralLenByPtr.at(constant) + 1) + "]>()";
                    else if (one.empty() && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(arg.Primary))
                        one = "nullptr";
                    if (one.empty() && CxxFunctionValueSpelling(arg, spelling))
                    {
                        // A function name stays the function lvalue it is; `&f` and a call result are pointers.
                        size_t at = spelling.find("(*)");
                        if (llvm::isa<llvm::Function>(arg.Primary) && !arg.IsCxxAddressOfFunction
                            && at != std::string::npos)
                            spelling.replace(at, 3, "(&)");
                        one = "declval<" + spelling + ">()";
                    }
                    if (one.empty() && !arg.TypeAndValue.Pointer && IsCxxRecord(arg.TypeAndValue.TypeName)
                        && CxxSpellingForCflatType(arg.TypeAndValue.TypeName, spelling))
                    {
                        const bool named = arg.Storage != nullptr || (!arg.CallerName.empty()
                            && FindVariableStorage(arg.CallerName).Storage != nullptr)
                            || (!arg.IsExplicitMove
                                && (arg.CxxLvalueKind == 1 || arg.CxxLvalueKind == 2))
                            || !arg.IsRvalue;
                        one = "declval<" + spelling + (named && !arg.IsExplicitMove ? " &" : "") + ">()";
                    }
                    else if (one.empty() && (arg.TypeAndValue.Pointer
                                               || (argumentValueType != nullptr
                                                   && argumentValueType->isPointerTy())))
                    {
                        std::string pointee = arg.TypeAndValue.TypeName.empty()
            ? arg.InferSourceTypeName.get() : arg.TypeAndValue.TypeName;
                        if (arg.TypeAndValue.ValuePointerDepth() >= 3)
                            pointee.append(arg.TypeAndValue.ValuePointerDepth() - 1, '*');
                        else if (arg.TypeAndValue.ElemPointer) pointee += "*";
                        if (!pointee.empty() && CxxSpellingForCflatType(pointee, spelling))
                            one = "declval<" + spelling + (referencePack && lvalueArgument ? " * &" : " *")
                                + ">()";
                        else if (opaqueRankingOk && CxxOpaqueCflatPointerSpelling(arg.TypeAndValue, spelling))
                            one = "declval<" + spelling + (referencePack && lvalueArgument ? " &" : "")
                                + ">()";
                    }
                    if (one.empty())
                    {
                        error = std::format("C++ constructor argument {} of '{}' cannot be ranked "
                                            "against its brace-list overloads", i + 1,
                                            DisplayCxxClassName(typeName));
                        return false;
                    }
                }
                callText += (i != 0 ? ", " : "") + one;
            }
            std::string candidatesText;
            for (const auto& candidate : selectorCandidates)
            {
                for (const auto& parameter : candidate.params) candidatesText += parameter + ",";
                candidatesText += ";";
            }
            selectorNs = std::format("__cflat_bsel_{:016x}",
                HashWrapperKey(typeName + "|" + candidatesText + "|" + callText));
            selectorSource = "namespace " + selectorNs + " {\ntemplate <class U> U && declval();\n"
                "template <class T> struct el;\n"
                "template <class T> struct el<std::initializer_list<T>> { using t = T; };\n"
                "template <class T> struct el<const std::initializer_list<T>> { using t = T; };\n"
                "template <class T> struct el<const std::initializer_list<T> &> { using t = T; };\n"
                "template <class T> struct el<std::initializer_list<T> &&> { using t = T; };\n"
                "template <class T, decltype(sizeof 0) N> struct el<T (&)[N]> { using t = T; };\n"
                "template <class T, decltype(sizeof 0) N> struct el<T (&&)[N]> { using t = T; };\n"
                "template <class T> struct nc { using t = T; };\n"
                "template <class T> struct nc<const T> { using t = T; };\n";
            std::string members;
            for (size_t c = 0; c < selectorCandidates.size(); ++c)
            {
                const auto& candidate = selectorCandidates[c];
                std::string tpl;
                std::string tplArgs;
                for (size_t t = 0; t < candidate.templateParams.size(); ++t)
                {
                    tpl += (tpl.empty() ? "template <" : ", ") + candidate.templateDeclarators[t];
                    tplArgs += (tplArgs.empty() ? "<" : ", ") + candidate.templateParams[t];
                }
                if (!tpl.empty()) { tpl += "> "; tplArgs += ">"; }
                std::string cand = tpl + "struct c" + std::to_string(c) + " {";
                members += tpl + "static auto sel(";
                for (size_t n = 0; n < candidate.params.size(); ++n)
                {
                    cand += " using p" + std::to_string(n) + " = " + candidate.params[n] + ";";
                    members += (n != 0 ? ", " : "") + candidate.params[n];
                    if (n >= candidate.required)
                        members += " = declval<" + candidate.params[n] + ">()";
                }
                selectorSource += cand + " };\n";
                members += ") -> c" + std::to_string(c) + tplArgs + ";\n";
            }
            selectorSource += "struct S {\n" + members + "};\nusing R = decltype(S::sel(" + callText
                + "));\n";
            for (const auto& [index, list] : backedList)
                selectorSource += "using Q" + std::to_string(index) + " = typename el<R::p"
                    + std::to_string(index) + ">::t;\nusing E" + std::to_string(index)
                    + " = typename nc<Q" + std::to_string(index) + ">::t;\n";
            selectorSource += "}\n";
            // The namespace is keyed by its own text only while the wrapper also keys on element
            // spellings: two wrappers may share it, so the incremental TU parses it once.
            cxxBraceSelectorSources_.insert(selectorSource);
            wrapperNeedsInitializerList = true;
        }
        size_t flatParameterIndex = 1;
        // Diagnostics only: each wrapper parameter's user argument, filled as the loop emits slots.
        std::vector<LLVMBackend::CxxDiagnosticWrapper::Slot> diagnosticSlots(1);
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            struct SlotOwner
            {
                std::vector<LLVMBackend::CxxDiagnosticWrapper::Slot>& slots;
                const size_t& nextFlat;
                LLVMBackend::CxxDiagnosticWrapper::Slot owner;
                ~SlotOwner() { while (slots.size() < nextFlat) slots.push_back(owner); }
            } slotOwner{ diagnosticSlots, flatParameterIndex,
                { i + 1, i + 1 < selected->paramNames.size() ? selected->paramNames[i + 1] : std::string() } };
            const auto* brace = braceForArgument(i);
            if (brace != nullptr && brace->hasPreconstructedClassBacking)
            {
                // Every constructor that fits takes initializer_list<E> here (the caller checked).
                BackedBrace backed;
                backed.argumentIndex = i;
                backed.flatIndex = flatParameterIndex++;
                if (brace->preconstructedClassData == nullptr
                    || !CxxSpellingForCflatType(brace->preconstructedClassElementType, backed.element))
                {
                    error = "the preconstructed C++ brace backing has no C++ element spelling";
                    return false;
                }
                const std::string listType = "std::initializer_list<" + backed.element + ">";
                const std::string il = "__cflat_il_" + std::to_string(i);
                parameterSpellings.push_back("const " + backed.element + " *");
                wrapperBodyPrefix += CxxInitializerListOverStorage(listType, il,
                    "p" + std::to_string(backed.flatIndex), brace->elements.size());
                callArguments.push_back(listType + "(" + il + ")");
                wrapperNeedsInitializerList = true;
                preconstructedBraces.push_back(std::move(backed));
                continue;
            }
            if (brace != nullptr)
            {
                const size_t rawIndex = i + 1;
                const size_t count = brace->elements.size();
                std::string listElement;
                std::string arrayElement;
                std::string listType;
                if (auto kind = backedList.find(i); kind != backedList.end())
                {
                    if (useSelector)
                    {
                        const std::string e = selectorNs + "::E" + std::to_string(i);
                        (kind->second ? listElement : arrayElement) = e;
                        listType = "std::initializer_list<" + selectorNs + "::Q"
                                 + std::to_string(i) + ">";
                        selectorElements[i] = true;
                    }
                    else
                    {
                        const std::string& parameter = selectorCandidates.front().params[i];
                        std::string extent;
                        if (kind->second)
                        {
                            listElement = CxxBraceTargetElementSpelling(parameter);
                            listType = StripCxxRefAndCv(parameter);
                        }
                        else
                            CxxArrayReferenceParameter(parameter, arrayElement, extent);
                    }
                }
                if (!listElement.empty() || !arrayElement.empty())
                {
                    const bool list = !listElement.empty();
                    BackedBrace backed;
                    backed.argumentIndex = i;
                    backed.flatIndex = flatParameterIndex++;
                    backed.element = list ? listElement : arrayElement;
                    const std::string p = "p" + std::to_string(backed.flatIndex);
                    const std::string n = std::to_string(count);
                    if (list)
                    {
                        wrapperNeedsInitializerList = true;
                        const std::string il = "__cflat_il_" + std::to_string(i);
                        parameterSpellings.push_back("const " + backed.element + " *");
                        wrapperBodyPrefix += CxxInitializerListOverStorage(listType, il, p, count);
                        // A prvalue copy binds a by-value, `const &` and `&&` parameter alike.
                        callArguments.push_back(listType + "(" + il + ")");
                    }
                    else
                    {
                        // A braced list is a prvalue: the xvalue binds `const T (&)[N]` and
                        // `T (&&)[N]`, never `T (&)[N]`, exactly like the list did.
                        parameterSpellings.push_back(backed.element + " (&)[" + n + "]");
                        callArguments.push_back("static_cast<" + backed.element + " (&&)[" + n
                                                + "]>(" + p + ")");
                    }
                    backedBraces.push_back(std::move(backed));
                    continue;
                }
                // A list copy-list-initializing a CLASS parameter through that class's own
                // initializer_list<E> constructor (an ArrayRef-like view) is backed the same way
                // when every constructor that fits takes that one class there.
                std::string classElement;
                std::string classSpelling;
                bool unknownListCtor = false;
                bool sawClassParameter = false;
                auto isRegisteredClassTarget = [&](const std::string& parameter) {
                    if (CxxBraceContainerKindOf(parameter) != CxxBraceContainerKind::Unsupported)
                        return false;
                    const std::string container = StripCxxRefAndCv(parameter);
                    // CREFID: an aggregate declares no constructor, so it hides no list constructor;
                    // its list stays the plain braced argument (a lambda would end a bound temporary).
                    TypeAndValue targetType;
                    if (MapCTypeToTypeAndValue(container, targetType, true) && !targetType.Pointer
                        && cxxRecordEntries_.contains(targetType.TypeName))
                        return !IsForeignCxxAggregateClass(targetType.TypeName);
                    auto known = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(container));
                    return known != cxxForeignTypeSpellings_.end()
                        && cxxRecordEntries_.contains(known->second)
                        && !IsForeignCxxAggregateClass(known->second);
                };
                if (backedList.empty() && !brace->hasCxxClassElements && !brace->elements.empty()
                    && CxxBraceElementsAllScalar(*brace))
                    for (const auto& member : Pin(record->second.members))
                    {
                        if (!fitsArity(member)) continue;
                        if (rawIndex >= member.paramTypes.size())
                        {
                            classElement.clear();
                            unknownListCtor = false;
                            break;
                        }
                        const std::string& rawParameter = member.paramTypes[rawIndex];
                        const std::string target = StripCxxRefAndCv(rawParameter);
                        if (target == ownerSpelling) continue;
                        if (!sawClassParameter)
                        {
                            classSpelling = target;
                            sawClassParameter = true;
                        }
                        else if (classSpelling != target)
                        {
                            classElement.clear();
                            unknownListCtor = false;
                            break;
                        }
                        const std::string e = CxxClassBraceListElement(rawParameter);
                        if (e.empty())
                        {
                            // Only a registered class may hide a templated list constructor; any
                            // other unlisted parameter declines as before.
                            if (!isRegisteredClassTarget(rawParameter))
                            {
                                classElement.clear();
                                unknownListCtor = false;
                                break;
                            }
                            classElement.clear();
                            unknownListCtor = true;
                            continue;
                        }
                        if (unknownListCtor || (!classElement.empty() && e != classElement))
                        {
                            classElement.clear();
                            unknownListCtor = false;
                            break;
                        }
                        classElement = e;
                    }
                // A class can have a templated initializer_list constructor that the header
                // extractor omits. Preserve the source element type and let clang select that
                // constructor from the caller-backed list in the generated thunk.
                if (classElement.empty() && unknownListCtor && sawClassParameter)
                    classElement = CxxBraceElementSpelling(*brace, classSpelling);
                if (!classElement.empty())
                {
                    BackedBrace backed;
                    backed.argumentIndex = i;
                    backed.flatIndex = flatParameterIndex++;
                    backed.element = classElement;
                    const std::string il = "__cflat_il_" + std::to_string(i);
                    wrapperNeedsInitializerList = true;
                    parameterSpellings.push_back("const " + classElement + " *");
                    wrapperBodyPrefix += CxxInitializerListOverStorage(
                        "std::initializer_list<" + classElement + ">", il,
                        "p" + std::to_string(backed.flatIndex), count);
                    if (unknownListCtor)
                    {
                        std::string directElements;
                        for (size_t element = 0; element < brace->elements.size(); ++element)
                        {
                            const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                            parameterSpellings.push_back(
                                CxxBraceElementParameterSpelling(brace->elements[element], classElement,
                                                                 classSpelling, element));
                            directElements += std::string(element == 0 ? "" : ", ") + parameter;
                        }
                        // The original call must stay viable (copy-list-init, so an explicit list
                        // constructor and an ambiguous overload refuse); filled in after the loop.
                        const std::string bracedCall = "__CFLAT_ORIGINAL_CALL__";
                        originalBraceSpellings.emplace_back(callArguments.size(),
                                                            "{" + directElements + "}");
                        callArguments.push_back("[&]<class __C = " + classSpelling + ">() -> __C { "
                            "if constexpr (!requires { " + bracedCall + "; }) return " + bracedCall + "; "
                            "else if constexpr (requires { __C(" + il + "); }) return __C(" + il
                            + "); else return __C{" + directElements + "}; }()");
                    }
                    else
                    {
                        // Copy-list-initialized as the list was; a bare `{il}` would also reach the
                        // owner's copy constructor through a nested conversion (ambiguous).
                        // The viability call re-spells it as the original `{p[0], ...}` (a lambda
                        // may not appear there).
                        std::string originalElements;
                        const std::string storage = "p" + std::to_string(backed.flatIndex);
                        for (size_t element = 0; element < count; ++element)
                            originalElements += std::string(element == 0 ? "" : ", ") + storage + "["
                                                + std::to_string(element) + "]";
                        originalBraceSpellings.emplace_back(callArguments.size(),
                                                            "{" + originalElements + "}");
                        callArguments.push_back("[&]() -> " + classSpelling + " { return { " + il
                                                + " }; }()");
                    }
                    if (unknownListCtor) templateListBackedBraces.insert(i);
                    backedBraces.push_back(std::move(backed));
                    continue;
                }
                // NESTAGG: a nested brace list into a by-value aggregate constructor parameter, or an
                // initializer_list of such aggregates: each leaf is a wrapper parameter. Unprovable
                // shapes fall through to the existing route, unchanged.
                const std::string nestedTarget = rawIndex < selected->paramTypes.size()
                    ? selected->paramTypes[rawIndex] : std::string();
                const std::string nestedElement = CxxBraceTargetElementSpelling(nestedTarget);
                const bool nestedClassList = CxxBraceContainerKindOf(nestedTarget)
                        == CxxBraceContainerKind::InitializerList
                    && !nestedElement.empty() && !IsCxxScalarBraceElement(nestedElement);
                if (brace->hasNestedBraceElements && rawIndex < selected->paramTypes.size()
                    && (CxxBraceContainerKindOf(nestedTarget) == CxxBraceContainerKind::Unsupported || nestedClassList))
                {
                    std::string nestedError;
                    std::string nestedCall;
                    std::vector<NamedVariable> leaves;
                    const size_t paramsBefore = parameterSpellings.size();
                    const size_t indexBefore = flatParameterIndex;
                    bool nestedDone = false;
                    if (nestedClassList)
                    {
                        // Each element is one aggregate of the list's element type: `{ {p0}, {p1} }`.
                        nestedDone = true;
                        nestedCall = "{";
                        for (size_t element = 0; element < brace->elements.size() && nestedDone; ++element)
                        {
                            const NamedVariable& source = brace->elements[element];
                            std::string inner;
                            nestedDone = source.IsCxxDirectConstruction && source.CxxDirectConstructionUsesBraces
                                && CxxNestedBraceAggregateCall(source.RareFields.get().CxxDirectConstructionArguments, nestedElement,
                                    flatParameterIndex, parameterSpellings, leaves, inner, nestedError);
                            if (nestedDone) nestedCall += (element != 0 ? ", " : "") + inner;
                        }
                        nestedCall += "}";
                    }
                    else
                        nestedDone = CxxNestedBraceAggregateCall(brace->elements, StripCxxRefAndCv(nestedTarget),
                            flatParameterIndex, parameterSpellings, leaves, nestedCall, nestedError);
                    if (nestedDone)
                    {
                        for (auto& owned : braceArguments)
                            if (owned.argumentIndex == brace->argumentIndex) owned.wrapperArguments = std::move(leaves);
                        callArguments.push_back(std::move(nestedCall));
                        continue;
                    }
                    if (!nestedError.empty())
                    {
                        error = nestedError;
                        return false;
                    }
                    parameterSpellings.resize(paramsBefore);
                    flatParameterIndex = indexBefore;
                }
                std::string braceType = CxxBraceElementSpelling(
                    *brace, rawIndex < selected->paramTypes.size() ? selected->paramTypes[rawIndex]
                                                                      : std::string());
                if (!brace->elements.empty() && braceType.empty())
                {
                    error = "brace arguments must contain scalar values of one type";
                    return false;
                }
                if (rawIndex < selected->paramTypes.size()
                    && braceType == CxxBraceTargetElementSpelling(selected->paramTypes[rawIndex])
                    && !CheckCxxBraceNarrowing(*brace, braceType, DisplayCxxClassName(typeName),
                                               "constructor", error))
                    return false;
                std::string braceCall = "{";
                for (size_t element = 0; element < brace->elements.size(); ++element)
                {
                    if (element != 0) braceCall += ", ";
                    parameterSpellings.push_back(CxxBraceElementParameterSpelling(
                        brace->elements[element], braceType,
                        rawIndex < selected->paramTypes.size() ? selected->paramTypes[rawIndex] : std::string(),
                        element));
                    const std::string param = "p" + std::to_string(flatParameterIndex++);
                    braceCall += brace->elements[element].RareFields.get().CxxImportedLiteral.empty()
                    ? param : brace->elements[element].RareFields.get().CxxImportedLiteral;
                }
                braceCall += "}";
                callArguments.push_back(std::move(braceCall));
            }
            else
            {
                const size_t rawIndex = i + 1;
                /*
                 * KMPAREN: with a forwarding `T&&` constructor template (not a selector candidate),
                 * a scalar argument keeps its caller category: `T &` / `const T &` binds the
                 * caller's object, a prvalue is forwarded as `T &&`, and clang ranks the real call.
                 */
                if (forwardingCtor && i < arguments.size())
                {
                    const NamedVariable& argument = arguments[i];
                    llvm::Type* valueType = argument.Primary != nullptr ? argument.Primary->getType()
                                                                        : argument.BaseType;
                    std::string ownType;
                    // FWDBR: an imported enum binds by its own type, not its promoted integer.
                    const std::string enumKey = ResolveEnumTypeName(argument.TypeAndValue.TypeName);
                    const bool importedEnum = !enumKey.empty() && !IsCflatOnlyUnscopedEnum(enumKey);
                    // FWDTPL: an unscoped imported enum keeps its own name (T deduces the enum, not its integer).
                    TypeAndValue enumIdentity;
                    enumIdentity.TypeName = enumKey;
                    if (!argument.TypeAndValue.Pointer && valueType != nullptr
                        && (valueType->isIntegerTy() || valueType->isFloatingPointTy())
                        && !IsCxxRecord(argument.TypeAndValue.TypeName)
                        && (importedEnum ? RankedCxxParameterBaseSpelling(enumIdentity, ownType)
                                         : CxxSpellingForCflatType(CxxBraceElementIdentity(argument), ownType)))
                    {
                        const std::string argumentName = "p" + std::to_string(flatParameterIndex++);
                        // RVMOVE r2: `move x` over a mutable scalar object binds x itself as an xvalue.
                        if (IsCxxMovedScalarBraceObject(argument))
                        {
                            parameterSpellings.push_back(ownType + " &&");
                            callArguments.push_back("static_cast<" + ownType + " &&>(" + argumentName + ")");
                            continue;
                        }
                        const bool constSource = IsCxxConstScalarSource(argument)
                            || argument.TypeAndValue.IsConstObject();
                        // A folded const object (CFlat `const` global) is still a const lvalue.
                        if (IsProvenCxxScalarLvalue(argument) || constSource)
                        {
                            parameterSpellings.push_back((constSource ? "const " : "") + ownType + " &");
                            callArguments.push_back(argumentName);
                        }
                        else
                        {
                            parameterSpellings.push_back(ownType);
                            callArguments.push_back("static_cast<" + ownType + " &&>(" + argumentName + ")");
                        }
                        continue;
                    }
                }
                // FWDBR r4: a class argument at a forwarding ctor template binds its own class type
                // (the template parameter T is not spellable in the wrapper).
                if (templateFits && i < arguments.size()
                    && !arguments[i].TypeAndValue.Pointer
                    && IsCxxRecord(arguments[i].TypeAndValue.TypeName))
                {
                    const NamedVariable& argument = arguments[i];
                    std::string classSpelling;
                    if (!CxxSpellingForCflatType(argument.TypeAndValue.TypeName, classSpelling))
                    {
                        error = "the C++ class argument has no C++ spelling";
                        return false;
                    }
                    const bool xvalue = argument.IsExplicitMove || argument.IsRvalue;
                    const bool isConst = argument.TypeAndValue.IsConstObject()
                        || CxxConstReceiverKind(argument) != 0;
                    const std::string spelling = (isConst ? "const " : "") + classSpelling
                        + (xvalue ? " &&" : " &");
                    const std::string argumentName = "p" + std::to_string(flatParameterIndex++);
                    parameterSpellings.push_back(spelling);
                    callArguments.push_back(xvalue
                        ? "static_cast<" + spelling + ">(" + argumentName + ")" : argumentName);
                    continue;
                }
                // FWDBR r6: a pointer argument is spelled from its pointee (all levels, const kept);
                // an unspellable pointee (a CFlat struct) refuses as the brace-list form does.
                if (templateFits && i < arguments.size() && arguments[i].TypeAndValue.Pointer)
                {
                    const NamedVariable& argument = arguments[i];
                    // FWDBR r7: a call-form argument keeps its source pointer type in OriginalArgumentType.
                    const TypeAndValue& pointerType = argument.TypeAndValue.TypeName.empty()
                    && argument.HasOriginalArgumentType && argument.OriginalArgumentType.get().Pointer
                    ? argument.OriginalArgumentType.get() : argument.TypeAndValue;
                    std::string pointerSpelling;
                    if (pointerType.TypeName.empty())
                    {
                        error.clear();  // the caller reports "has no constructor accepting this brace list"
                        return false;
                    }
                    if (!CxxBraceDeferredParameterSpelling(pointerType, pointerSpelling))
                    {
                        error = std::format("C++ brace-list element type '{}' has no C++ spelling",
                                            DisplayTypeNameForDiagnostic(pointerType.TypeName));
                        return false;
                    }
                    const bool xvalue = argument.IsExplicitMove || argument.IsRvalue;
                    const std::string spelling = pointerSpelling
                        + (pointerType.IsConstObject() ? " const" : "") + (xvalue ? " &&" : " &");
                    const std::string argumentName = "p" + std::to_string(flatParameterIndex++);
                    parameterSpellings.push_back(spelling);
                    callArguments.push_back(xvalue
                        ? "static_cast<" + spelling + ">(" + argumentName + ")" : argumentName);
                    continue;
                }
                // FWDBR r5: a CFlat struct argument has no C++ spelling; refuse it as the brace-list form does.
                if (templateFits && i < arguments.size()
                    && !arguments[i].TypeAndValue.Pointer && !arguments[i].TypeAndValue.TypeName.empty())
                {
                    std::string unusedSpelling;
                    if (!CxxSpellingForCflatType(arguments[i].TypeAndValue.TypeName, unusedSpelling))
                    {
                        error = std::format("C++ brace-list element type '{}' has no C++ spelling",
                                            DisplayTypeNameForDiagnostic(arguments[i].TypeAndValue.TypeName));
                        return false;
                    }
                }
                if (!backedList.empty())
                {
                    // The chosen constructor's own parameter (clang's pick among several).
                    const std::string selectedParameter = useSelector
                        ? selectorNs + "::R::p" + std::to_string(i)
                        : selectorCandidates.front().params[i];
                    parameterSpellings.push_back(selectedParameter);
                    const std::string argument = "p" + std::to_string(flatParameterIndex++);
                    callArguments.push_back("static_cast<" + selectedParameter + ">("
                                            + argument + ")");
                    continue;
                }
                if (rawIndex >= selected->paramTypes.size())
                {
                    error = "the C++ constructor has too few parameters for this call";
                    return false;
                }
                // FWDBR r4: `move cx` of a const scalar is a const xvalue: `const T &&` (clang: const T&).
                if (i < arguments.size() && IsCxxMovedConstScalarObject(arguments[i]))
                {
                    std::string constType;
                    if (CxxSpellingForCflatType(CxxBraceElementIdentity(arguments[i]), constType))
                    {
                        const std::string argumentName = "p" + std::to_string(flatParameterIndex++);
                        parameterSpellings.push_back("const " + constType + " &&");
                        callArguments.push_back("static_cast<const " + constType + " &&>(" + argumentName + ")");
                        continue;
                    }
                }
                if (scalarReferenceSet && i < arguments.size())
                {
                    std::string rankedType;
                    const std::string argumentName = "p" + std::to_string(flatParameterIndex++);
                    if (rankedParameterSpelling(i, rankedType))
                    {
                        parameterSpellings.push_back(rankedType);
                        callArguments.push_back("static_cast<" + rankedType + ">("
                                                + argumentName + ")");
                        continue;
                    }
                    std::string sourceType;
                    const auto& argument = arguments[i];
                    if (!CxxSpellingForCflatType(argument.TypeAndValue.TypeName, sourceType))
                    {
                        error = std::format("C++ constructor argument {} of '{}' has no C++ spelling",
                                            i + 1, DisplayCxxClassName(typeName));
                        return false;
                    }
                    if (argument.TypeAndValue.Pointer)
                    {
                        // DECLREF r2: a const pointee keeps its const only at a declared `const T *` parameter.
                        const TypeAndValue& pointer = argument.TypeAndValue;
                        const bool pointeeConst = pointer.ValuePointerDepth() == 1
                            && (pointer.PointeeConstBit() || (pointer.PointeeConstMask() & 1u) != 0);
                        const bool declaredConstPointer = rawIndex < selected->paramTypes.size()
                            && selected->paramTypes[rawIndex].starts_with("const ");
                        sourceType = (pointeeConst && declaredConstPointer ? "const " : "") + sourceType + " *";
                    }
                    else if (!argument.IsRvalue && (argument.CxxLvalueKind == 1
                                                     || argument.CxxLvalueKind == 2))
                    {
                        // DECLREF: a const `T&` parameter keeps the source's const (only a mutable one takes CGSIB3's `T&`).
                        const bool declaredConst = rawIndex < selected->paramTypes.size()
                            && selected->paramTypes[rawIndex].starts_with("const ");
                        sourceType = ((ownConstChecked && !declaredConst && IsOwnConstBindingProven(argument))
                                      ? std::string() : ConstSiblingSpelling(argument)) + sourceType + " &";
                    }
                    parameterSpellings.push_back(sourceType);
                    // DECLREF: argumentName already took this slot above; a second ++ skipped it.
                    callArguments.push_back(argumentName);
                    continue;
                }
                // CONSTBR: a const scalar lvalue at a non-const scalar `T&` keeps its const (see RequestCxxBraceFunction).
                const std::string& declaredSpelling = selected->paramTypes[rawIndex];
                const bool mutableScalarRef = !declaredSpelling.starts_with("const ")
                    && declaredSpelling.ends_with("&") && !declaredSpelling.ends_with("&&")
                    && declaredSpelling.find('*') == std::string::npos
                    && (IsPrimitiveTypeName(StripCxxRefAndCv(declaredSpelling))
                        || (i < arguments.size() && CxxEnumArgumentMatchesReferent(arguments[i],
                                                                                   declaredSpelling)));
                // CGSIB3: an own-checked const source keeps `T&`, so the caller's const check words the refusal.
                parameterSpellings.push_back(mutableScalarRef && i < arguments.size()
                    && !(ownConstChecked && IsOwnConstBindingProven(arguments[i]))
                    ? ConstSiblingSpelling(arguments[i]) + declaredSpelling : declaredSpelling);
                callArguments.push_back("p" + std::to_string(flatParameterIndex++));
            }
        }

        std::string targetCall = ownerSpelling + "(";
        for (size_t i = 0; i < callArguments.size(); ++i)
        {
            if (i != 0) targetCall += ", ";
            targetCall += callArguments[i];
        }
        targetCall += ")";
        if (!templateListBackedBraces.empty())
        {
            std::vector<std::string> originalArguments = callArguments;
            for (const auto& [index, spelling] : originalBraceSpellings)
                originalArguments[index] = spelling;
            std::string originalCall = ownerSpelling + "(";
            for (size_t i = 0; i < originalArguments.size(); ++i)
            {
                if (i != 0) originalCall += ", ";
                originalCall += originalArguments[i];
            }
            originalCall += ")";
            const std::string placeholder = "__CFLAT_ORIGINAL_CALL__";
            for (size_t pos = targetCall.find(placeholder); pos != std::string::npos;
                 pos = targetCall.find(placeholder, pos + originalCall.size()))
                targetCall.replace(pos, placeholder.size(), originalCall);
        }
        std::string hashKey = "ctor" + typeName + targetCall;
        for (const auto& param : parameterSpellings) hashKey += param;
        for (const auto& brace : braceArguments)
        {
            hashKey += "|brace|";
            hashKey += std::to_string(brace.parameterIndex);
            hashKey += std::to_string(brace.elements.size());
            hashKey += CxxBraceElementSpelling(brace,
                brace.parameterIndex + 1 < selected->paramTypes.size()
                    ? selected->paramTypes[brace.parameterIndex + 1] : std::string());
        }
        hashKey += selectorSource + wrapperBodyPrefix;
        wrapperName = std::format("__cflat_tpl_{:016x}", HashWrapperKey(hashKey));
        cxxDiagnosticWrappers_[wrapperName] = { DisplayCxxClassName(typeName), typeName,
            std::move(diagnosticSlots) };
        std::string wrapperSource = wrapperNeedsInitializerList
            ? "#include <initializer_list>\n#include <new>\n" : std::string();
        wrapperSource += selectorSource;
        wrapperSource += "extern \"C\" __attribute__((weak)) void " + wrapperName + "(";
        for (size_t i = 0; i < parameterSpellings.size(); ++i)
        {
            if (i != 0) wrapperSource += ", ";
            const std::string name = "p" + std::to_string(i);
            // An array-reference declarator names its parameter inside the parentheses.
            if (const size_t ref = parameterSpellings[i].find("(&)"); ref != std::string::npos)
                wrapperSource += std::string(parameterSpellings[i]).insert(ref + 2, name);
            else
                wrapperSource += parameterSpellings[i] + " " + name;
        }
        wrapperSource += ")";
        if (selected->isNoexcept) wrapperSource += " noexcept";
        wrapperSource += " { " + wrapperBodyPrefix + "new (p0) " + targetCall + "; }\n";

        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        std::vector<size_t> macroGroups;
        // XHDR: a plain argument's enum or folded header global is spelled by its C++ name in the wrapper.
        for (const auto& argument : arguments)
        {
            AddCxxFoldedOwnerGroup(argument, groupIt->second, macroGroups);
            const std::string enumName = ResolveEnumTypeName(argument.TypeAndValue.TypeName);
            AddCxxSymbolOwnerGroup(enumName, groupIt->second, macroGroups);
        }
        for (const auto& brace : braceArguments)
            for (const auto& element : brace.elements)
            {
                AddCxxFoldedOwnerGroup(element, groupIt->second, macroGroups);
                if (element.IsCxxMacroGlobal && !element.RareFields.get().CxxImportedLiteral.empty())
                    if (auto macroGroup = cxxConstantMacroOwnerGroup_.find(
                            element.RareFields.get().CxxImportedLiteral);
                        macroGroup != cxxConstantMacroOwnerGroup_.end()
                        && macroGroup->second != groupIt->second)
                        macroGroups.push_back(macroGroup->second);
                const std::string enumName = ResolveEnumTypeName(element.TypeAndValue.TypeName);
                AddCxxSymbolOwnerGroup(enumName, groupIt->second, macroGroups);
            }
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName, macroGroups);
        if (group.headers.empty())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "BRACE_CTOR",
                                         bound, wrapperError))
        {
            error = std::format("C++ brace constructor call '{}' does not match (clang: {})",
                                typeName, FirstCxxErrorLine(wrapperError));
            return false;
        }
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, selected->file.empty() ? group.headers.front() : selected->file);
        bool registered = false;
        if (auto it = functionTable.find(wrapperName); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                { registered = true; break; }
        if (!registered)
        {
            error = "the generated C++ brace constructor wrapper could not be registered";
            return false;
        }
        for (const BackedBrace& backed : preconstructedBraces)
        {
            auto brace = std::find_if(braceArguments.begin(), braceArguments.end(),
                [&](const CxxBraceArgument& b) { return b.argumentIndex == backed.argumentIndex; });
            if (brace == braceArguments.end() || backed.flatIndex >= bound.params.size())
            {
                error = "the generated C++ brace wrapper has an unexpected parameter layout";
                return false;
            }
            NamedVariable data;
            data.TypeAndValue = bound.params[backed.flatIndex];
            data.TypeAndValue.VariableName.clear();
            data.Primary = brace->preconstructedClassData;
            data.BaseType = data.Primary->getType();
            data.IsRvalue = true;
            brace->wrapperArguments.clear();
            brace->wrapperArguments.push_back(std::move(data));
        }
        for (const BackedBrace& backed : backedBraces)
        {
            auto brace = std::find_if(braceArguments.begin(), braceArguments.end(),
                [&](const CxxBraceArgument& b) { return b.argumentIndex == backed.argumentIndex; });
            TypeAndValue elementType;
            llvm::Type* elementTy = nullptr;
            if (selectorElements.count(backed.argumentIndex) != 0
                && backed.flatIndex < bound.params.size())
            {
                // clang's pick, from the canonical parameter: `const E *` or `E (&)[N]`.
                std::string element;
                std::string extent;
                const std::string spelled = backed.flatIndex < bound.paramSpellings.size()
                    ? bound.paramSpellings[backed.flatIndex] : std::string();
                if (!CxxArrayReferenceParameter(spelled, element, extent))
                {
                    element = spelled;
                    if (element.ends_with("*")) element.pop_back();
                    element = TrimCxxBraceType(element);
                }
                if (MapCTypeToTypeAndValue(element, elementType, true) && !elementType.Pointer)
                    elementTy = GetType(elementType);
            }
            else if (MapCTypeToTypeAndValue(backed.element, elementType, true))
                elementTy = GetType(elementType);
            if (brace == braceArguments.end() || backed.flatIndex >= bound.params.size()
                || elementTy == nullptr
                || (!elementTy->isIntegerTy() && !elementTy->isFloatingPointTy()))
            {
                error = std::format("C++ brace-list element type '{}' has no scalar layout",
                                    backed.element);
                return false;
            }
            NamedVariable data;
            if (!EmitCxxBraceBacking(*brace, elementType, elementTy, bound.params[backed.flatIndex],
                                     DisplayCxxClassName(typeName), "constructor", data, error))
                return false;
            brace->wrapperArguments.clear();
            brace->wrapperArguments.push_back(std::move(data));
            if (templateListBackedBraces.count(backed.argumentIndex) != 0)
                brace->wrapperArguments.insert(brace->wrapperArguments.end(), brace->elements.begin(),
                                               brace->elements.end());
        }
        ExpandCxxBraceArguments(arguments, braceArguments);
        return true;
}

// Typed C++ constant text for a compile-time constant scalar brace element, else empty.

/*
 * A brace element that reads an imported enumerator or integer macro constant records the constant, so
 * narrowing reads it as a constant expression (clang does). A CFlat-declared enumerator is not recorded.
 */
void LLVMBackend::RecordCxxConstantBraceElement(NamedVariable& element, llvm::Value* value)
{
        if (element.RarePtrs.engaged()) element.RarePtrs.mut().CxxConstantValue = nullptr;
        if (element.TypeAndValue.Pointer || element.TypeAndValue.ElemPointer) return;
        // A scoped enumerator converts to no integer: its constant value is not a brace constant.
        if (element.TypeAndValue.IsScopedEnum
            || IsScopedEnumTypeName(ResolveEnumTypeName(element.TypeAndValue.TypeName))) return;
        auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
        auto* global = load != nullptr ? llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()) : nullptr;
        if (global == nullptr || !global->hasInitializer()) return;
        const bool cflatEnumerator = CflatEnumeratorConstant(
            global, ResolveEnumTypeName(element.TypeAndValue.TypeName)) != nullptr;
        if (!element.IsCxxMacroGlobal && !IsImportedEnumeratorStorage(global) && !cflatEnumerator) return;
        element.RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxConstantValue, llvm::dyn_cast<llvm::ConstantInt>(global->getInitializer()));
}

/*
 * A floating brace source folded to its constant: a literal, imported macro or constexpr global, and
 * supported arithmetic or casts over those. A CFlat local
 * or a call is a runtime value; anything else is not provably either (Unfoldable).
 */
LLVMBackend::CxxBraceConstantKind LLVMBackend::EvaluateCxxBraceFloatConstant(llvm::Value* value,
                                                                            const TypeAndValue& root,
                                                                            llvm::ConstantFP*& folded)
{
        using Kind = CxxBraceConstantKind;
        folded = nullptr;
        if (value == nullptr || !value->getType()->isFloatingPointTy()) return Kind::NonConstant;
        if (auto* constant = llvm::dyn_cast<llvm::ConstantFP>(value))
        {
            folded = constant;
            return Kind::Known;
        }
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand());
            if (global == nullptr) return Kind::NonConstant;   // a named local or a field read
            auto* init = llvm::dyn_cast_or_null<llvm::ConstantFP>(GlobalConstantValue(global));
            if (init == nullptr) return Kind::NonConstant;
            if (cxxMacroGlobalNames_.count(global->getName().str()) != 0
                || global->getMetadata("cflat.cxx.constexpr.float") != nullptr
                || IsImportedEnumeratorStorage(global))
            {
                folded = init;
                return Kind::Known;
            }
            // CFlat file-scope const floating objects are not C++ constant expressions.
            return Kind::NonConstant;
        }
        // A call result or a parameter is a runtime value.
        if (llvm::isa<llvm::CallBase>(value) || llvm::isa<llvm::Argument>(value)) return Kind::NonConstant;
        if (auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(value))
        {
            llvm::ConstantFP* lhs = nullptr;
            llvm::ConstantFP* rhs = nullptr;
            const Kind lhsKind = EvaluateCxxBraceFloatConstant(binary->getOperand(0), root, lhs);
            const Kind rhsKind = EvaluateCxxBraceFloatConstant(binary->getOperand(1), root, rhs);
            if (lhsKind == Kind::NonConstant || rhsKind == Kind::NonConstant) return Kind::NonConstant;
            if (lhsKind != Kind::Known || rhsKind != Kind::Known) return Kind::Unfoldable;
            llvm::APFloat result = lhs->getValueAPF();
            const llvm::APFloat& other = rhs->getValueAPF();
            llvm::APFloat::opStatus status = llvm::APFloat::opOK;
            switch (binary->getOpcode())
            {
            case llvm::Instruction::FAdd: status = result.add(other, llvm::APFloat::rmNearestTiesToEven); break;
            case llvm::Instruction::FSub: status = result.subtract(other, llvm::APFloat::rmNearestTiesToEven); break;
            case llvm::Instruction::FMul: status = result.multiply(other, llvm::APFloat::rmNearestTiesToEven); break;
            case llvm::Instruction::FDiv: status = result.divide(other, llvm::APFloat::rmNearestTiesToEven); break;
            default: return Kind::Unfoldable;
            }
            // Division by zero and a NaN-producing operation are not C++ constant expressions (clang);
            // an overflow to infinity still is.
            if ((status & (llvm::APFloat::opDivByZero | llvm::APFloat::opInvalidOp)) != 0)
                return Kind::NonConstant;
            folded = llvm::ConstantFP::get(binary->getContext(), result);
            return Kind::Known;
        }
        if (auto* unary = llvm::dyn_cast<llvm::UnaryOperator>(value))
        {
            if (unary->getOpcode() != llvm::Instruction::FNeg) return Kind::Unfoldable;
            llvm::ConstantFP* operand = nullptr;
            const Kind operandKind = EvaluateCxxBraceFloatConstant(unary->getOperand(0), root, operand);
            if (operandKind != Kind::Known) return operandKind;
            llvm::APFloat negated = operand->getValueAPF();
            negated.changeSign();
            folded = llvm::ConstantFP::get(unary->getContext(), negated);
            return Kind::Known;
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
        {
            llvm::APInt condition;
            const Kind conditionKind = EvaluateCxxBraceConstant(select->getCondition(), root, condition);
            if (conditionKind == Kind::NonConstant) return Kind::NonConstant;
            if (conditionKind == Kind::Known)
                return EvaluateCxxBraceFloatConstant(!condition.isZero() ? select->getTrueValue()
                                                                         : select->getFalseValue(),
                                                    root, folded);
            const Kind trueKind = EvaluateCxxBraceFloatConstant(select->getTrueValue(), root, folded);
            const Kind falseKind = EvaluateCxxBraceFloatConstant(select->getFalseValue(), root, folded);
            return trueKind == Kind::NonConstant || falseKind == Kind::NonConstant
                ? Kind::NonConstant : Kind::Unfoldable;
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            auto incomingKind = [&]() {
                for (llvm::Value* incoming : phi->incoming_values())
                    if (EvaluateCxxBraceFloatConstant(incoming, root, folded) == Kind::NonConstant)
                        return Kind::NonConstant;
                return Kind::Unfoldable;
            };
            if (phi->getNumIncomingValues() != 2) return incomingKind();
            auto armSide = [](const llvm::BasicBlock* arm, const llvm::CondBrInst*& branch) {
                const llvm::BasicBlock* current = arm;
                for (unsigned steps = 0; steps < 8; ++steps)
                {
                    const llvm::BasicBlock* predecessor = current->getSinglePredecessor();
                    if (predecessor == nullptr) return -1;
                    if (auto* conditional = llvm::dyn_cast_or_null<llvm::CondBrInst>(
                            predecessor->getTerminator()))
                    {
                        branch = conditional;
                        if (conditional->getSuccessor(0) == current
                            && conditional->getSuccessor(1) != current) return 1;
                        if (conditional->getSuccessor(1) == current
                            && conditional->getSuccessor(0) != current) return 0;
                        return -1;
                    }
                    current = predecessor;
                }
                return -1;
            };
            const llvm::CondBrInst* branchA = nullptr;
            const llvm::CondBrInst* branchB = nullptr;
            const int sideA = armSide(phi->getIncomingBlock(0), branchA);
            const int sideB = armSide(phi->getIncomingBlock(1), branchB);
            if (sideA < 0 || sideB < 0 || branchA != branchB || sideA == sideB)
                return incomingKind();
            llvm::APInt condition;
            const Kind conditionKind = EvaluateCxxBraceConstant(branchA->getCondition(), root, condition);
            if (conditionKind == Kind::NonConstant) return Kind::NonConstant;
            if (conditionKind == Kind::Unfoldable) return incomingKind();
            const unsigned chosen = (!condition.isZero() ? 1 : 0) == sideA ? 0 : 1;
            return EvaluateCxxBraceFloatConstant(phi->getIncomingValue(chosen), root, folded);
        }
        if (auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
        {
            if (cast->getOpcode() == llvm::Instruction::FPExt)
            {
                llvm::ConstantFP* operand = nullptr;
                const Kind operandKind = EvaluateCxxBraceFloatConstant(cast->getOperand(0), root, operand);
                if (operandKind != Kind::Known) return operandKind;
                folded = operand;   // widening keeps the value exactly
                return Kind::Known;
            }
            if (cast->getOpcode() == llvm::Instruction::SIToFP || cast->getOpcode() == llvm::Instruction::UIToFP)
            {
                llvm::APInt integer;
                const Kind integerKind = EvaluateCxxBraceConstant(cast->getOperand(0), root, integer);
                if (integerKind == Kind::NonConstant) return Kind::NonConstant;
                if (integerKind != Kind::Known) return Kind::Unfoldable;
                llvm::APFloat converted(cast->getType()->getFltSemantics());
                converted.convertFromAPInt(integer, cast->getOpcode() == llvm::Instruction::SIToFP,
                                           llvm::APFloat::rmNearestTiesToEven);
                folded = llvm::ConstantFP::get(cast->getContext(), converted);
                return Kind::Known;
            }
        }
        return Kind::Unfoldable;
}

// The const integer local whose storage is `slot`, with its folded initializer (declaration-time fold).
std::optional<int64_t> LLVMBackend::FoldedConstLocalAt(const llvm::Value* slot) const
{
        if (slot == nullptr) return std::nullopt;
        for (const auto& frame : stackNamedVariable)
            for (const auto& entry : frame.namedVariable)
                if (entry.second.Storage == slot && entry.second.ConstFoldInt.has_value())
                    return entry.second.ConstFoldInt;
        return std::nullopt;
}

/*
 * A named C++ brace source is a constant expression when every leaf is a literal, an imported enumerator or
 * macro, a folded const local, or a file-scope const integer with a constant initializer. Arithmetic, casts,
 * comparisons, selects and CFlat's ternary diamonds over constant leaves fold here.
 */
LLVMBackend::CxxBraceConstantKind LLVMBackend::EvaluateCxxBraceConstant(llvm::Value* value,
                                                                       const TypeAndValue& root,
                                                                       llvm::APInt& out)
{
        using Kind = CxxBraceConstantKind;
        if (value == nullptr || !value->getType()->isIntegerTy()) return Kind::NonConstant;
        if (llvm::isa<llvm::PoisonValue>(value)) return Kind::NonConstant;
        if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value))
        {
            out = constant->getValue();
            return Kind::Known;
        }
        const unsigned width = value->getType()->getIntegerBitWidth();
        // Folds one operand pair: NonConstant wins over Unfoldable, Unfoldable over Known.
        auto combine = [](Kind a, Kind b) {
            if (a == Kind::NonConstant || b == Kind::NonConstant) return Kind::NonConstant;
            if (a == Kind::Unfoldable || b == Kind::Unfoldable) return Kind::Unfoldable;
            return Kind::Known;
        };
        auto operationUnsigned = [&](const llvm::BinaryOperator* binary) -> std::optional<bool> {
            if (auto* metadata = binary->getMetadata("cflat.cxx.brace.unsigned");
                metadata != nullptr && metadata->getNumOperands() == 1)
                if (auto* constant = llvm::dyn_cast<llvm::ConstantAsMetadata>(metadata->getOperand(0)))
                    if (auto* integer = llvm::dyn_cast<llvm::ConstantInt>(constant->getValue()))
                        return integer->isOne();
            const unsigned bits = binary->getType()->getIntegerBitWidth();
            if (root.IsUnsignedInteger() == static_cast<int>(bits)) return true;
            if (root.IsUnsignedInteger() == -1 && root.IsInteger() == static_cast<int>(bits)) return false;
            return std::nullopt;
        };
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value))
        {
            llvm::Value* pointer = load->getPointerOperand();
            if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(pointer))
            {
                NamedVariable leaf;
                leaf.TypeAndValue = root;
                leaf.Primary = load;
                leaf.IsCxxMacroGlobal = cxxMacroGlobalNames_.count(global->getName().str()) != 0;
                // An imported enumerator or integer macro: its global's constant initializer.
                RecordCxxConstantBraceElement(leaf, load);
                if (leaf.RarePtrs.get().CxxConstantValue != nullptr)
                {
                    out = leaf.RarePtrs.get().CxxConstantValue->getValue().sextOrTrunc(width);
                    return Kind::Known;
                }
                // A file-scope const integer object with a constant initializer (not a mutable global).
                for (const auto& [name, storage] : globalNamedVariable)
                {
                    if (storage != global) continue;
                    auto type = globalVariableTypes.find(name);
                    if (type == globalVariableTypes.end() || type->second.Pointer || type->second.ConstArraySize != 0
                        || !type->second.IsConstObject())
                        break;
                    if (auto* init = llvm::dyn_cast_or_null<llvm::ConstantInt>(global->getInitializer()))
                    {
                        out = init->getValue().sextOrTrunc(width);
                        return Kind::Known;
                    }
                    break;
                }
                return Kind::NonConstant;   // a mutable global read
            }
            if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(pointer))
            {
                if (auto folded = FoldedConstLocalAt(alloca))
                {
                    out = llvm::APInt(width, static_cast<uint64_t>(*folded), true, /*implicitTrunc*/ true);
                    return Kind::Known;
                }
                // A user local (named slot, not folded) is a runtime read.
                bool namedSlot = false;
                for (const auto& frame : stackNamedVariable)
                    for (const auto& entry : frame.namedVariable)
                        if (entry.second.Storage == alloca) namedSlot = true;
                if (namedSlot) return Kind::NonConstant;
                // A compiler temporary (the `&&` / `||` result slot): its stored values decide.
                static thread_local std::vector<const llvm::Value*> temporariesInFlight;
                if (std::find(temporariesInFlight.begin(), temporariesInFlight.end(), alloca)
                    != temporariesInFlight.end())
                    return Kind::Unfoldable;
                temporariesInFlight.push_back(alloca);
                Kind result = Kind::Unfoldable;
                // Follows the branches that constant conditions select, from the slot's first store to this
                // load; the last store on that path is the value read. False on any unknown branch.
                auto reachingStore = [&](llvm::Value*& reaching) {
                    llvm::Function* fn = load->getFunction();
                    llvm::BasicBlock* cur = nullptr;
                    for (llvm::BasicBlock& block : *fn)
                    {
                        const bool stores = std::any_of(block.begin(), block.end(), [&](llvm::Instruction& inst) {
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                            return store != nullptr && store->getPointerOperand() == alloca;
                        });
                        if (stores) { cur = &block; break; }
                    }
                    llvm::Value* last = nullptr;
                    for (unsigned steps = 0; cur != nullptr && steps < 64; ++steps)
                    {
                        for (llvm::Instruction& inst : *cur)
                        {
                            if (&inst == load) { reaching = last; return last != nullptr; }
                            auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                            if (store != nullptr && store->getPointerOperand() == alloca) last = store->getValueOperand();
                        }
                        llvm::Instruction* term = cur->getTerminator();
                        llvm::BasicBlock* next = nullptr;
                        if (auto* branch = llvm::dyn_cast_or_null<llvm::BranchInst>(term))
                        {
                            if (!branch->isConditional()) next = branch->getSuccessor(0);
                            else
                            {
                                llvm::APInt cond;
                                if (EvaluateCxxBraceConstant(branch->getCondition(), root, cond) != Kind::Known)
                                    return false;
                                next = branch->getSuccessor(cond.isZero() ? 1 : 0);
                            }
                        }
                        else if (auto* invoke = llvm::dyn_cast_or_null<llvm::InvokeInst>(term))
                            next = invoke->getNormalDest();
                        cur = next;
                    }
                    return false;
                };
                llvm::Value* reaching = nullptr;
                if (reachingStore(reaching) && reaching != nullptr)
                    result = EvaluateCxxBraceConstant(reaching, root, out);
                else
                {
                    for (llvm::User* user : alloca->users())
                    {
                        auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                        if (store == nullptr || store->getPointerOperand() != alloca) continue;
                        llvm::APInt ignored;
                        if (EvaluateCxxBraceConstant(store->getValueOperand(), root, ignored) == Kind::NonConstant)
                        {
                            result = Kind::NonConstant;
                            break;
                        }
                    }
                }
                temporariesInFlight.pop_back();
                return result;
            }
            return Kind::NonConstant;   // a field or element read
        }
        // A call result or a parameter is a runtime value.
        if (llvm::isa<llvm::CallBase>(value) || llvm::isa<llvm::Argument>(value)) return Kind::NonConstant;
        if (auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(value))
        {
            llvm::APInt lhs, rhs;
            const Kind both = combine(EvaluateCxxBraceConstant(binary->getOperand(0), root, lhs),
                                      EvaluateCxxBraceConstant(binary->getOperand(1), root, rhs));
            if (both != Kind::Known) return both;
            const unsigned bits = lhs.getBitWidth();
            switch (binary->getOpcode())
            {
            case llvm::Instruction::Add:
            case llvm::Instruction::Sub:
            case llvm::Instruction::Mul:
            {
                const auto isUnsigned = operationUnsigned(binary);
                if (!isUnsigned || *isUnsigned)
                {
                    out = binary->getOpcode() == llvm::Instruction::Add ? lhs + rhs
                        : binary->getOpcode() == llvm::Instruction::Sub ? lhs - rhs : lhs * rhs;
                    return Kind::Known;
                }
                bool overflow = false;
                out = binary->getOpcode() == llvm::Instruction::Add ? lhs.sadd_ov(rhs, overflow)
                    : binary->getOpcode() == llvm::Instruction::Sub ? lhs.ssub_ov(rhs, overflow)
                                                                    : lhs.smul_ov(rhs, overflow);
                return overflow ? Kind::NonConstant : Kind::Known;
            }
            case llvm::Instruction::And: out = lhs & rhs; return Kind::Known;
            case llvm::Instruction::Or: out = lhs | rhs; return Kind::Known;
            case llvm::Instruction::Xor: out = lhs ^ rhs; return Kind::Known;
            case llvm::Instruction::Shl:
            case llvm::Instruction::LShr:
            case llvm::Instruction::AShr:
                // An over-wide shift is no constant expression (clang refuses it as well).
                if (rhs.uge(bits)) return Kind::NonConstant;
                out = binary->getOpcode() == llvm::Instruction::Shl ? lhs.shl(rhs)
                    : binary->getOpcode() == llvm::Instruction::LShr ? lhs.lshr(rhs) : lhs.ashr(rhs);
                return Kind::Known;
            case llvm::Instruction::SDiv:
            case llvm::Instruction::SRem:
                // Division by zero and INT_MIN / -1 are no constant expression.
                if (rhs.isZero() || (lhs.isMinSignedValue() && rhs.isAllOnes())) return Kind::NonConstant;
                out = binary->getOpcode() == llvm::Instruction::SDiv ? lhs.sdiv(rhs) : lhs.srem(rhs);
                return Kind::Known;
            case llvm::Instruction::UDiv:
            case llvm::Instruction::URem:
                if (rhs.isZero()) return Kind::NonConstant;
                out = binary->getOpcode() == llvm::Instruction::UDiv ? lhs.udiv(rhs) : lhs.urem(rhs);
                return Kind::Known;
            default:
                return Kind::Unfoldable;
            }
        }
        if (auto* compare = llvm::dyn_cast<llvm::ICmpInst>(value))
        {
            llvm::APInt lhs, rhs;
            const Kind both = combine(EvaluateCxxBraceConstant(compare->getOperand(0), root, lhs),
                                      EvaluateCxxBraceConstant(compare->getOperand(1), root, rhs));
            if (both != Kind::Known) return both;
            out = llvm::APInt(width, llvm::ICmpInst::compare(lhs, rhs, compare->getPredicate()) ? 1 : 0);
            return Kind::Known;
        }
        if (auto* cast = llvm::dyn_cast<llvm::CastInst>(value))
        {
            llvm::APInt operand;
            const Kind operandKind = EvaluateCxxBraceConstant(cast->getOperand(0), root, operand);
            if (operandKind != Kind::Known) return operandKind;
            switch (cast->getOpcode())
            {
            case llvm::Instruction::SExt: out = operand.sext(width); return Kind::Known;
            case llvm::Instruction::ZExt: out = operand.zext(width); return Kind::Known;
            case llvm::Instruction::Trunc: out = operand.trunc(width); return Kind::Known;
            default: return Kind::Unfoldable;
            }
        }
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
        {
            llvm::APInt condition, arm;
            const Kind condKind = EvaluateCxxBraceConstant(select->getCondition(), root, condition);
            if (condKind == Kind::NonConstant) return Kind::NonConstant;
            if (condKind == Kind::Known)
                return EvaluateCxxBraceConstant(!condition.isZero() ? select->getTrueValue()
                                                                    : select->getFalseValue(), root, out);
            // An unknown condition: the select is constant only if both arms are; no fold is made.
            const Kind trueKind = EvaluateCxxBraceConstant(select->getTrueValue(), root, arm);
            const Kind falseKind = EvaluateCxxBraceConstant(select->getFalseValue(), root, arm);
            return combine(trueKind, falseKind) == Kind::NonConstant ? Kind::NonConstant : Kind::Unfoldable;
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
        {
            // CFlat lowers `c ? a : b` to a diamond: the condition block branches to two single-predecessor
            // arms that both reach the join, and the join's PHI picks the arm value.
            // Not a recognised diamond: a runtime incoming value refuses, anything else is accepted.
            auto incomingKind = [&]() {
                for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i)
                {
                    llvm::APInt ignored;
                    if (EvaluateCxxBraceConstant(phi->getIncomingValue(i), root, ignored) == Kind::NonConstant)
                        return Kind::NonConstant;
                }
                return Kind::Unfoldable;
            };
            if (phi->getNumIncomingValues() != 2) return incomingKind();
            // Which side of a conditional branch leads to `arm`: 1 true, 0 false, -1 not a diamond arm.
            // An arm that calls (an invoke's normal destination) is reached through single-predecessor
            // blocks, so walk that chain up to the conditional branch.
            auto armSide = [](const llvm::BasicBlock* arm, const llvm::CondBrInst*& branch) {
                const llvm::BasicBlock* cur = arm;
                for (unsigned steps = 0; steps < 8; ++steps)
                {
                    const llvm::BasicBlock* pred = cur->getSinglePredecessor();
                    if (pred == nullptr) return -1;
                    if (auto* cond = llvm::dyn_cast_or_null<llvm::CondBrInst>(pred->getTerminator()))
                    {
                        branch = cond;
                        if (cond->getSuccessor(0) == cur && cond->getSuccessor(1) != cur) return 1;
                        if (cond->getSuccessor(1) == cur && cond->getSuccessor(0) != cur) return 0;
                        return -1;
                    }
                    cur = pred;
                }
                return -1;
            };
            const llvm::CondBrInst* branchA = nullptr;
            const llvm::CondBrInst* branchB = nullptr;
            const int sideA = armSide(phi->getIncomingBlock(0), branchA);
            const int sideB = armSide(phi->getIncomingBlock(1), branchB);
            if (sideA < 0 || sideB < 0 || branchA != branchB || sideA == sideB) return incomingKind();
            llvm::APInt condition;
            const Kind condKind = EvaluateCxxBraceConstant(branchA->getCondition(), root, condition);
            if (condKind == Kind::NonConstant) return Kind::NonConstant;
            if (condKind == Kind::Unfoldable) return incomingKind();
            const unsigned takenIndex = (!condition.isZero() ? 1 : 0) == sideA ? 0 : 1;
            return EvaluateCxxBraceConstant(phi->getIncomingValue(takenIndex), root, out);
        }
        // Any other shape is not understood: unknown, so the caller accepts it as master did.
        return Kind::Unfoldable;
}

std::string LLVMBackend::CxxImportedConstantLiteral(const NamedVariable& element) const
{
        // Imported constants become typed expressions, preserving C++ list-narrowing checks.
        const bool scopedEnum = element.TypeAndValue.IsScopedEnum
            || IsScopedEnumTypeName(ResolveEnumTypeName(element.TypeAndValue.TypeName));
        if (element.TypeAndValue.Pointer || element.Storage == nullptr
            || (scopedEnum && !element.IsCxxMacroGlobal))
            return {};
        // A constant macro is spelled by name: clang expands it to its own C++ type (enum, bool, int).
        if (element.IsCxxMacroGlobal && cxxConstantMacroNames_.count(element.Storage->getName().str()) != 0)
            return element.Storage->getName().str();
        // A CFlat enumerator is a constant of its backing integer: spelled as that type, value kept.
        const std::string enumKey = ResolveEnumTypeName(element.TypeAndValue.TypeName);
        if (const llvm::ConstantInt* value = CflatEnumeratorConstant(element.Storage, enumKey))
        {
            std::string backing;
            if (!CxxCflatEnumBackingSpelling(enumKey, backing) || value->getBitWidth() > 64) return {};
            TypeAndValue probe;
            probe.TypeName = GetEnumBackingType(enumKey);
            const std::string literal = probe.IsUnsignedInteger() > 0
                ? std::to_string(value->getZExtValue()) : std::to_string(value->getSExtValue());
            return "(" + backing + ")" + literal;
        }
        if (!element.IsCxxMacroGlobal && !IsImportedEnumeratorStorage(element.Storage)) return {};
        if (IsImportedEnumeratorStorage(element.Storage))
        {
            // An unnamed-enum enumerator has no enum TypeName: its name is its C++ expression.
            if (const std::string* unnamed = CxxUnnamedEnumExpression(element.Storage))
                return *unnamed;
            // An unscoped enumerator is spelled as its qualified name: its C++ type is the
            // enumeration, not the backing integer. The global is named `ns.A` (`A` at file scope).
            const std::string name = element.Storage->getName().str();
            const std::string enumType = element.TypeAndValue.TypeName;
            const size_t enumDot = enumType.rfind('.');
            const size_t nameDot = name.rfind('.');
            const std::string enumScope = enumDot == std::string::npos ? std::string() : enumType.substr(0, enumDot);
            const std::string nameScope = nameDot == std::string::npos ? std::string() : name.substr(0, nameDot);
            // `ns.A.e` is the enumerator of enum `ns.A` (spelled `ns::A::e`, valid for an unscoped enum);
            // `ns.e` is one declared directly in the namespace.
            if (enumScope != nameScope && enumType != nameScope) return {};
            std::string qualified;
            for (char c : name)
            {
                if (c == '.') qualified += "::";
                else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') qualified += c;
                else return {};
            }
            return qualified;
        }
        const TypeAndValue& tv = element.TypeAndValue;
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(element.Storage);
        auto* value = llvm::dyn_cast_or_null<llvm::ConstantInt>(GlobalConstantValue(global));
        if (value == nullptr || value->getBitWidth() > 64) return {};
        const std::string enumName = ResolveEnumTypeName(tv.TypeName);
        if (!enumName.empty() || !tv.Rare.get().EnumBacking.empty() || scopedEnum)
        {
            std::string enumSpelling;
            if (!CxxSpellingForCflatType(tv.TypeName, enumSpelling)) return {};
            const std::string backingName = tv.Rare.get().EnumBacking.empty()
                ? GetEnumBackingType(enumName) : tv.Rare.get().EnumBacking;
            if (backingName.empty()) return {};
            TypeAndValue backingType;
            backingType.TypeName = backingName;
            const bool isUnsigned = backingType.IsUnsignedInteger() != -1;
            const std::string literal = isUnsigned
                ? std::to_string(value->getZExtValue()) + "ULL"
                : value->getValue().isMinSignedValue()
                    ? std::string("(-9223372036854775807LL - 1)")
                    : std::to_string(value->getSExtValue()) + "LL";
            return "static_cast<" + enumSpelling + ">(" + literal + ")";
        }
        // Signedness and width come from the imported TYPE, not the APInt's high bit: an unsigned
        // 4294967295U is not -1, and an unsigned ULLONG_MAX stays 2^64-1.
        const bool isUnsigned = tv.IsUnsignedInteger() != -1;
        if (!isUnsigned && tv.TypeName != "bool" && tv.IsInteger() == -1) return {};
        std::string spelled;
        if (!CxxSpellingForCflatType(tv.TypeName, spelled)) return {};
        if (value->getValue().isMinSignedValue())
        {
            const std::string minimum = value->getBitWidth() <= 32
                ? "(-2147483647 - 1)" : "(-9223372036854775807LL - 1)";
            return "static_cast<" + spelled + ">(" + minimum + ")";
        }
        const bool negative = !isUnsigned && value->getValue().isNegative();
        const std::string digits = isUnsigned ? std::to_string(value->getZExtValue())
                                              : std::to_string(negative ? -value->getSExtValue() : value->getSExtValue());
        if (spelled == "int")
            return negative ? "(-" + digits + ")" : digits;
        std::string suffix;
        if (spelled == "unsigned int") suffix = "U";
        else if (spelled == "long") suffix = "L";
        else if (spelled == "unsigned long") suffix = "UL";
        else if (spelled == "long long") suffix = "LL";
        else if (spelled == "unsigned long long") suffix = "ULL";
        return "static_cast<" + spelled + ">(" + (negative ? "(-" + digits + suffix + ")" : digits + suffix) + ")";
}

bool LLVMBackend::CxxRecordFieldTypeSpelling(const std::string& typeName,
                                              const std::string& fieldName,
                                              std::string& spelling,
                                              bool* isReference) const
{
        spelling.clear();
        if (isReference != nullptr) *isReference = false;
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end()) return false;
        auto field = std::find_if(record->second.fields.begin(), record->second.fields.end(),
            [&](const CRecordFieldEntry& candidate) { return candidate.name == fieldName; });
        if (field == record->second.fields.end()) return false;
        spelling = field->ctype;
        if (isReference != nullptr) *isReference = CxxBraceFieldIsReference(spelling);
        return !spelling.empty();
}

// Drops array extents outside the template brackets into 'dims'; false when a declarator there is
// a pointer, a reference or a function (a template ARGUMENT may be any of them).
static bool SplitCxxClassValueSpelling(const std::string& spelling, std::string& element,
                                       std::vector<uint64_t>& dims)
{
        element.clear();
        dims.clear();
        int angleDepth = 0;
        for (size_t i = 0; i < spelling.size(); ++i)
        {
            const char ch = spelling[i];
            if (ch == '<') ++angleDepth;
            else if (ch == '>' && angleDepth > 0) --angleDepth;
            else if (angleDepth == 0 && (ch == '*' || ch == '&' || ch == '(')) return false;
            else if (angleDepth == 0 && ch == '[')
            {
                const size_t close = spelling.find(']', i);
                const uint64_t extent = close == std::string::npos
                    ? 0 : std::strtoull(spelling.c_str() + i + 1, nullptr, 10);
                if (extent == 0) return false;
                dims.push_back(extent);
                i = close;
                continue;
            }
            element += ch;
        }
        while (!element.empty() && std::isspace((unsigned char)element.back())) element.pop_back();
        return !element.empty();
}

bool LLVMBackend::CxxSpellingIsNonClassArray(const std::string& spelling)
{
        std::string element;
        std::vector<uint64_t> dims;
        // A declarator spelling is a class value only when it is not an array of pointers.
        if (!SplitCxxClassValueSpelling(spelling, element, dims))
            return spelling.find("*[") != std::string::npos;
        TypeAndValue mapped;
        return !dims.empty() && MapCTypeToTypeAndValue(CxxMemberValueSpelling(element), mapped, true)
            && (mapped.Pointer || IsPrimitiveTypeName(ResolveTypeAlias(mapped.TypeName))
                || IsCxxEnumField(mapped));
}

bool LLVMBackend::IsCxxEnumField(const TypeAndValue& field)
{
        std::string enumSpelling;
        return field.IsScopedEnum || enumBackingTypes.count(field.TypeName) != 0
            || !ResolveEnumTypeName(field.TypeName).empty()
            || CxxImportedEnumElementSpelling(field.TypeName, enumSpelling);
}

bool LLVMBackend::CxxFieldStoresBitwise(const TypeAndValue& field, const std::string& spelling)
{
        if (field.Pointer || field.ElemPointer || field.IsFunctionPointer || field.IsArrayView)
            return true;
        const bool array = field.ConstArraySize > 0;
        if (array && CxxSpellingIsNonClassArray(spelling)) return true;
        const std::string type = ResolveTypeAlias(field.TypeName);
        if (IsCxxRecord(type)) return !IsForeignNontrivialCxxClass(type);
        // An array of no record is an opaque class blob unless clang spelled a non-class array.
        return !array && (IsPrimitiveTypeName(type) || IsCxxEnumField(field));
}

LLVMBackend::StructData LLVMBackend::CxxRecordWithFieldClasses(const std::string& typeName)
{
        StructData record = GetDataStructure(typeName);
        const std::string ownerName = ResolveTypeAlias(typeName);
        auto entry = cxxRecordEntries_.find(ownerName);
        auto ownerIt = cxxTypeOwnerGroup_.find(ownerName);
        if (entry == cxxRecordEntries_.end() || ownerIt == cxxTypeOwnerGroup_.end()) return record;
        const size_t ownerGroup = ownerIt->second;
        // A request can move the maps, so take the spellings first.
        const std::vector<CRecordFieldEntry> entryFields = entry->second.fields;
        for (auto& stored : record.StructFields)
        {
            // Only opaque storage: a std:: specialization is bound on first access, and a template
            // with a pointer argument never is.
            if (stored.ConstArraySize == 0 || stored.Pointer
                || (stored.TypeName != "u8" && stored.TypeName != "u16" && stored.TypeName != "u32"
                    && stored.TypeName != "u64"))
                continue;
            auto field = std::find_if(entryFields.begin(), entryFields.end(),
                [&](const CRecordFieldEntry& f) { return f.name == stored.VariableName; });
            if (field == entryFields.end() || field->isBitfield || field->sizeBytes == 0) continue;
            std::string element;
            std::vector<uint64_t> dims;
            if (!SplitCxxClassValueSpelling(field->ctype, element, dims)) continue;
            const std::string member = CxxMemberValueSpelling(element);
            if (member.find('<') == std::string::npos) continue;
            const std::string identity = CanonicalCxxForeignIdentity(CxxFieldIdentitySpelling(member));
            // std::array is the one std:: template a brace list initializes as an aggregate.
            if (identity.empty()
                || (member.starts_with("std::") && !identity.starts_with("std.array$")))
                continue;
            auto requested = cxxForeignRequests_.find(identity);
            if (requested == cxxForeignRequests_.end())
            {
                CxxRequestGroup group = MakeCxxClassRequestGroup(ownerGroup, ownerName);
                if (group.headers.empty()) continue;
                CxxRequestGroupScope groupScope(*this, &group);
                std::string error;
                // The layout is all a brace check needs.
                if (!RequestCxxForeignType(identity, member, error, /*needDefinitions*/ false,
                                           /*explicitInstantiation*/ false))
                    continue;
            }
            else if (!requested->second.empty()) continue;
            TypeAndValue bound;
            if (!MapCTypeToTypeAndValue(member, bound, true) || bound.Pointer
                || bound.ConstArraySize != 0)
                continue;
            EnsureCxxRecordProjected(bound.TypeName, true);
            auto* classTy = cxxRecords_.count(bound.TypeName) == 0 ? nullptr : GetType(bound);
            if (classTy == nullptr || !classTy->isSized()) continue;
            uint64_t size = module->getDataLayout().getTypeAllocSize(classTy).getFixedValue();
            for (uint64_t extent : dims) size *= extent;
            if (size != field->sizeBytes) continue;
            bound.VariableName = stored.VariableName;
            if (!dims.empty())
            {
                bound.ConstArraySize = dims.front();
                if (dims.size() > 1)
                    bound.Rare.mut().ConstInnerDimensions.assign(dims.begin() + 1, dims.end());
            }
            static_cast<TypeAndValue&>(stored) = bound;
        }
        return record;
}

bool LLVMBackend::CxxRecordDeclaresMember(const std::string& typeName,
                                          const std::string& memberName) const
{
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end()) return false;
        const CRecordEntry& entry = record->second;
        return std::find(entry.declaredMemberNames.begin(), entry.declaredMemberNames.end(), memberName)
                != entry.declaredMemberNames.end()
            || std::any_of(entry.fields.begin(), entry.fields.end(), [&](const CRecordFieldEntry& field) {
                return !field.inherited && field.name == memberName;
            })
            || std::any_of(entry.members.begin(), entry.members.end(), [&](const auto& member) {
                return member.name == memberName && !member.isUsingShadow;
            })
            || std::any_of(entry.staticVars.begin(), entry.staticVars.end(), [&](const auto& variable) {
                return variable.name == memberName;
            });
}

bool LLVMBackend::CxxDirectRecordFieldTypeSpelling(const std::string& typeName,
                                                  const std::string& fieldName,
                                                  std::string& spelling) const
{
        spelling.clear();
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end()) return false;
        auto field = std::find_if(record->second.fields.begin(), record->second.fields.end(),
            [&](const CRecordFieldEntry& candidate) {
                return !candidate.inherited && candidate.name == fieldName;
            });
        if (field == record->second.fields.end()) return false;
        spelling = field->ctype;
        return !spelling.empty();
}

/*
 * AGSMOVE: element `index` of a C++20 paren-aggregate `T(args)` initializes this record's
 * declared field `index` (no bases, no union, no anonymous or unnamed members up to it).
 * True when that field is not a reference; `member` is its CFlat type.
 */
bool LLVMBackend::CxxParenAggregateValueMember(const std::string& typeName, size_t index,
        size_t arity, TypeAndValue& member)
{
        member = {};
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end() || !record->second.isCxx || !record->second.isAggregate
            || record->second.isUnion || record->second.hasBases || !record->second.bases.empty()
            || index >= arity || arity > record->second.fields.size())
            return false;
        const auto& fields = record->second.fields;
        for (size_t i = 0; i <= index; ++i)
            if (fields[i].name.empty() || fields[i].isAnonymousMember || fields[i].inherited)
                return false;
        if (fields[index].isBitfield || CxxBraceFieldIsReference(fields[index].ctype)) return false;
        auto structure = GetDataStructure(resolvedType);
        for (const auto& candidate : structure.StructFields)
        {
            if (candidate.VariableName != fields[index].name) continue;
            if (candidate.Pointer || candidate.PointerDepth != 0 || candidate.ElemPointer
                || candidate.IsAlias || candidate.IsArrayView || candidate.ConstArraySize != 0)
                return false;
            member.TypeName = ResolveTypeAlias(candidate.TypeName);
            return !member.TypeName.empty();
        }
        return false;
}

size_t LLVMBackend::CxxAggregateBaseCount(const std::string& typeName) const
{
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        return record == cxxRecordEntries_.end() ? 0 : record->second.bases.size();
}

std::string LLVMBackend::CxxAggregateBaseTypeAt(const std::string& typeName, size_t index) const
{
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end() || index >= record->second.bases.size())
            return {};
        const auto& base = record->second.bases[index];
        if (base.access != cflat_cinterop::AccessPublic || base.isVirtual) return {};
        return ResolveCxxBaseRecordName(base);
}

size_t LLVMBackend::CxxAggregateBaseFieldCountAt(const std::string& typeName,
                                                  size_t index) const
{
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end() || index >= record->second.bases.size()) return 0;
        const auto& base = record->second.bases[index];
        if (base.access != cflat_cinterop::AccessPublic || base.isVirtual) return 0;
        const std::string baseType = ResolveCxxBaseRecordName(base);
        auto baseRecord = cxxRecordEntries_.find(baseType);
        return baseRecord == cxxRecordEntries_.end() ? 0 : baseRecord->second.fields.size();
}

std::string LLVMBackend::CxxAggregateFlattenedFieldNameAt(const std::string& typeName,
                                                          size_t index) const
{
        const std::string resolvedType = ResolveTypeAlias(typeName);
        auto record = cxxRecordEntries_.find(resolvedType);
        if (record == cxxRecordEntries_.end() || index >= record->second.fields.size()) return {};
        return record->second.fields[index].name;
}

// Spell every pointee-level const/volatile qualifier; top-level pointer cv stays with its reference.
bool LLVMBackend::CxxPointerTypeSpelling(const TypeAndValue& type, std::string& spelling) const
{
        const int depth = type.ValuePointerDepth();
        if (!type.Pointer || type.TypeName.empty() || depth < 1 || depth >= 32
            || !CxxSpellingForCflatType(type.TypeName, spelling))
            return false;
        const uint32_t constMask = type.PointeeConstMask();
        uint32_t volatileMask = type.CxxVolatileMask;
        if (type.IsCxxPointeeVolatile) volatileMask |= uint32_t{ 1 } << (depth - 1);
        const bool baseConst = (constMask & 1u) != 0;
        const bool baseVolatile = (volatileMask & (uint32_t{ 1 } << (depth - 1))) != 0;
        spelling = std::string(baseConst ? "const " : "")
            + (baseVolatile ? "volatile " : "") + spelling;
        for (int star = 1; star <= depth; ++star)
        {
            // Depth 1 keeps the brace-element spelling `T *` that clang echoes in diagnostics.
            spelling += depth == 1 ? " *" : "*";
            if (star == depth) continue;
            const bool pointerConst = (constMask & (uint32_t{ 1 } << star)) != 0;
            const bool pointerVolatile = (volatileMask
                & (uint32_t{ 1 } << (depth - star - 1))) != 0;
            if (pointerConst || pointerVolatile)
            {
                spelling += ' ';
                if (pointerConst) spelling += "const";
                if (pointerConst && pointerVolatile) spelling += ' ';
                if (pointerVolatile) spelling += "volatile";
            }
        }
        return true;
}

bool LLVMBackend::CxxBraceDeferredParameterSpelling(const TypeAndValue& type,
                                                     std::string& spelling) const
{
        if (type.TypeName.empty() || type.IsAlias || type.IsRvalueRef || type.IsArrayView
            || type.IsUnique || type.IsFunctionPointer)
            return false;
        if (!type.Pointer && IsCxxRecord(type.TypeName)) return false;
        if (type.Pointer) return CxxPointerTypeSpelling(type, spelling);
        return CxxSpellingForCflatType(type.TypeName, spelling);
}

bool LLVMBackend::CxxOpaqueCflatPointerSpelling(const TypeAndValue& type,
                                                std::string& spelling) const
{
        if (!type.Pointer || type.ValuePointerDepth() != 1 || type.TypeName.empty()
            || type.IsCxxPointeeVolatile)
            return false;
        std::string pointee;
        if (CxxSpellingForCflatType(type.TypeName, pointee)) return false;
        spelling = type.PointeeConst() ? "const void *" : "void *";
        return true;
}

/*
 * BRACEPRV: a class prvalue element `T(args)` deferred into a brace list is spelled as that
 * construction inside the wrapper, so clang builds it in place (no temporary moved in). Each
 * constructor argument it does not spell inline becomes a wrapper parameter (appended to
 * parameterTypes, its argument to `forwarded`) in flattened order. False when an argument kind
 * cannot cross; the caller then keeps the element on the eager temporary path.
 */
bool LLVMBackend::SpellCxxBraceDeferredConstruction(const NamedVariable& construction,
                                                     size_t& nextParameter,
                                                     std::vector<std::string>& parameterTypes,
                                                     std::vector<NamedVariable>* forwarded,
                                                     std::string& expression, std::string& error)
{
        if (!construction.RareFields.get().CxxDeferredTernaryShape.empty())
        {
            if (construction.RareFields.get().CxxDirectConstructionArguments.size() < 2)
                return false;
            const auto& children = construction.RareFields.get().CxxDirectConstructionArguments;
            const bool capturedCall = construction.RareFields.get().CxxDeferredTernaryShape.starts_with("@F1");
            std::vector<std::string> names;
            names.reserve(children.size());
            for (size_t i = 0; i < children.size(); ++i)
            {
                const NamedVariable& child = children[i];
                // TERNELIDE: a `?:` arm's captured call is the arm itself, a prvalue clang elides.
                if (!capturedCall && i >= 1 && child.IsCxxDirectConstruction)
                {
                    std::string nested;
                    if (!SpellCxxBraceDeferredConstruction(child, nextParameter, parameterTypes,
                            forwarded, nested, error))
                        return false;
                    names.push_back("(" + nested + ")");
                    continue;
                }
                if (i >= 2 && child.IsCxxDirectConstruction)
                {
                    // A class argument built here lives to the end of the full expression, like the
                    // by-value parameter clang builds; the callable takes its address.
                    std::string nested, type;
                    if (!CxxSpellingForCflatType(child.RareFields.get().CxxDirectConstructionType, type)
                        || !SpellCxxBraceDeferredConstruction(child, nextParameter, parameterTypes,
                            forwarded, nested, error))
                        return false;
                    // No builtin (the wrapper may name only its includes); no overloaded `operator&`.
                    names.push_back("[](" + type + "&& t) { return reinterpret_cast<" + type
                        + "*>(&reinterpret_cast<char&>(t)); }(" + nested + ")");
                    continue;
                }
                std::string spelling;
                if (i == 0)
                    spelling = "int";
                else if ((capturedCall && i == 1) || child.TypeAndValue.IsFunctionPointer
                    || IsCxxFunctionDesignatorArgument(child))
                {
                    if (!CxxThinFunctionPointerSpelling(child.TypeAndValue, spelling, false, i == 1))
                        return false;
                }
                else
                {
                    const TypeAndValue& type = child.TypeAndValue;
                    if (!CxxBraceDeferredParameterSpelling(type, spelling)) return false;
                }
                const std::string name = "p" + std::to_string(nextParameter++);
                // A callable taking a function pointer has no CFlat import spelling: it crosses
                // as `void *` and is cast back to its function type inside the wrapper.
                const bool hasFunctionTypeSignature = std::any_of(
                    child.TypeAndValue.Rare.get().FuncPtrParams.begin(),
                    child.TypeAndValue.Rare.get().FuncPtrParams.end(),
                    [](const TypeAndValue::FuncPtrParam& p) { return p.FunctionTypeSignature != nullptr; });
                if (i == 1 && hasFunctionTypeSignature)
                {
                    names.push_back("reinterpret_cast<" + spelling + ">(" + name + ")");
                    parameterTypes.push_back("void *");
                    if (forwarded != nullptr)
                    {
                        NamedVariable opaque = child;
                        opaque.TypeAndValue = TypeAndValue{ .TypeName = "void", .Pointer = true, .PointerDepth = 1 };
                        forwarded->push_back(std::move(opaque));
                    }
                    continue;
                }
                names.push_back(name);
                parameterTypes.push_back(std::move(spelling));
                if (forwarded != nullptr) forwarded->push_back(child);
            }
            const std::string& shape = construction.RareFields.get().CxxDeferredTernaryShape;
            if (shape.starts_with("@F1"))
                return SpellCxxCapturedCallShape(shape, names, expression);
            expression.clear();
            for (size_t at = 0; at < shape.size(); )
            {
                if (shape[at] != '@') { expression += shape[at++]; continue; }
                ++at;
                if (at < shape.size() && shape[at] == 'S')
                {
                    expression += names.front();
                    ++at;
                    continue;
                }
                if (at < shape.size() && shape[at] == 'G') { ++at; continue; }
                const bool call = at < shape.size() && shape[at] == 'F';
                if (call) ++at;
                // TERNELIDE: a place arm crosses as its object's address; the wrapper reads it.
                const bool place = !call && at < shape.size() && shape[at] == 'P';
                if (place) { ++at; expression += "*"; }
                const size_t begin = at;
                while (at < shape.size() && std::isdigit(static_cast<unsigned char>(shape[at]))) ++at;
                if (begin == at) return false;
                const size_t child = static_cast<size_t>(std::stoul(shape.substr(begin, at - begin)));
                if (child >= names.size()) return false;
                expression += names[child];
                if (call) expression += "()";
            }
            return true;
        }
        if (construction.RareFields.get().CxxDirectConstructionType.empty())
        {
            if (!construction.CxxDirectConstructionUsesBraces) return false;
            std::string arguments;
            for (const auto& argument : construction.RareFields.get().CxxDirectConstructionArguments)
            {
                std::string child;
                if (argument.IsCxxDirectConstruction)
                {
                    if (!SpellCxxBraceDeferredConstruction(argument, nextParameter,
                            parameterTypes, forwarded, child, error))
                        return false;
                }
                else if (IsCxxNullTypedArgument(argument)
                    || IsBareNullptrBraceLiteral(argument))
                    child = "nullptr";
                else if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(argument.Storage);
                         unnamedEnum != nullptr)
                    child = *unnamedEnum;
                else if (std::string literal = argument.IsStringLiteral
                        ? CxxStringLiteralArrayLvalue(argument, nextParameter) : std::string();
                         !literal.empty())
                {
                    // A string literal is its own `const char[N]` lvalue, as on the typed path.
                    ++nextParameter;
                    parameterTypes.push_back(argument.TypeAndValue.TypeName == "c8"
                        ? "const char8_t *" : "const char *");
                    if (forwarded != nullptr) forwarded->push_back(argument);
                    child = std::move(literal);
                }
                else
                {
                    TypeAndValue argumentType = argument.TypeAndValue;
                    if (argumentType.TypeName.empty())
                    {
                        llvm::Type* valueType = argument.Primary != nullptr
                            ? argument.Primary->getType() : argument.BaseType;
                        std::string typeName;
                        if (argumentType.Pointer)
                            typeName = !argument.InferSourceTypeName.empty()
                    ? argument.InferSourceTypeName.get()
                                : DeclaredPrimitiveIdentityForCxxArgument(argument, valueType);
                        else
                        {
                            typeName = !argument.LiteralIdentity.empty()
                    ? argument.LiteralIdentity.get()
                                : CxxArithIdentityForArgument(argument, valueType);
                            if (typeName.empty())
                                typeName = DeclaredPrimitiveIdentityForCxxArgument(argument, valueType);
                            if (typeName.empty() && valueType != nullptr)
                            {
                                if (valueType->isFloatTy()) typeName = "float";
                                else if (valueType->isDoubleTy()) typeName = "double";
                                else if (valueType->isIntegerTy())
                                {
                                    const unsigned bits = valueType->getIntegerBitWidth();
                                    typeName = bits == 1 ? "bool" : bits <= 8 ? "i8"
                                        : bits <= 16 ? "short" : bits <= 32 ? "int" : "i64";
                                }
                            }
                        }
                        argumentType.TypeName = std::move(typeName);
                    }
                    std::string spelling;
                    if (argument.IsStringLiteral)
                        return false;
                    if (!CxxBraceDeferredParameterSpelling(argumentType, spelling))
                        return false;
                    std::string constant = argument.RareFields.get().CxxImportedLiteral;
                    if (constant.empty())
                        constant = CxxFoldedConstLvalueText(argument, spelling,
                            DirectBraceConstantText(argument, spelling,
                                                    IsNullPointerConstantArgument(argument, true)));
                    if (!constant.empty())
                        child = std::move(constant);
                    else
                    {
                        const std::string parameter = "p" + std::to_string(nextParameter++);
                        parameterTypes.push_back(std::move(spelling));
                        if (forwarded != nullptr)
                        {
                            NamedVariable forwardedArgument = argument;
                            forwardedArgument.TypeAndValue = argumentType;
                            forwarded->push_back(std::move(forwardedArgument));
                        }
                        child = parameter;
                    }
                }
                arguments += (arguments.empty() ? "" : ", ") + child;
            }
            expression = "{" + arguments + "}";
            return true;
        }
        if (const std::string refusal = CxxConstructorRvalueRefBindRefusal(
                construction.RareFields.get().CxxDirectConstructionType,
                construction.RareFields.get().CxxDirectConstructionArguments);
            !refusal.empty())
        {
            error = refusal;
            return false;
        }
        std::string typeSpelling;
        if (!CxxSpellingForCflatType(construction.RareFields.get().CxxDirectConstructionType, typeSpelling))
            return false;
        std::string arguments;
        for (const auto& argument : construction.RareFields.get().CxxDirectConstructionArguments)
        {
            std::string child;
            const auto& argType = argument.TypeAndValue;
            if (argument.IsCxxDirectConstruction)
            {
                if (!SpellCxxBraceDeferredConstruction(argument, nextParameter, parameterTypes,
                        forwarded, child, error))
                    return false;
            }
            else if (argument.IsDefaultArgument || !argument.RareFields.get().CxxClosureSignature.empty()
                || argType.ElemPointer)
                return false;
            else if (IsCxxFunctionDesignatorArgument(argument) || argType.IsFunctionPointer)
            {
                // A named function crosses as its pointer and is re-spelled as the function
                // lvalue; a function pointer value crosses by value.
                TypeAndValue functionType = argType;
                const bool designator = IsCxxFunctionDesignatorArgument(argument);
                if (designator && argument.Primary != nullptr)
                    if (auto* fn = llvm::dyn_cast<llvm::Function>(argument.Primary->stripPointerCasts()))
                        if (const FunctionSymbol* symbol = FindSymbolForFunction(fn))
                            functionType = FuncPtrSigOfSymbol(*symbol);
                std::string spelling;
                if (!CxxThinFunctionPointerSpelling(functionType, spelling)) return false;
                const std::string parameter = "p" + std::to_string(nextParameter++);
                parameterTypes.push_back(std::move(spelling));
                if (forwarded != nullptr) forwarded->push_back(argument);
                child = designator ? "(*" + parameter + ")" : parameter;
            }
            else if (std::string literal = argType.Pointer || argument.IsStringLiteral
                    ? CxxStringLiteralArrayLvalue(argument, nextParameter) : std::string();
                     !literal.empty())
            {
                // A string literal is its own `const char[N]` lvalue, as at a C++ call.
                ++nextParameter;
                parameterTypes.push_back(argType.TypeName == "c8" ? "const char8_t *" : "const char *");
                if (forwarded != nullptr) forwarded->push_back(argument);
                child = std::move(literal);
            }
            else if (IsCxxNullTypedArgument(argument) || IsBareNullptrBraceLiteral(argument))
                child = "nullptr";
            else if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(argument.Storage);
                     unnamedEnum != nullptr)
                child = *unnamedEnum;
            else
            {
                std::string spelling;
                // The call-argument builder may blank a primitive TypeName; recover its identity.
                std::string typeName = argType.TypeName;
                llvm::Type* valueType = argument.Primary != nullptr
                    ? argument.Primary->getType() : argument.BaseType;
                if (typeName.empty() && argType.Pointer)
                    typeName = !argument.InferSourceTypeName.empty() ? argument.InferSourceTypeName.get()
                        : DeclaredPrimitiveIdentityForCxxArgument(argument, valueType);
                if (typeName.empty() && !argType.Pointer)
                {
                    typeName = !argument.LiteralIdentity.empty() ? argument.LiteralIdentity.get()
                        : DeclaredPrimitiveIdentityForCxxArgument(argument, valueType);
                    if (typeName.empty()) typeName = argument.InferSourceTypeName;
                    if (typeName.empty() && valueType != nullptr)
                    {
                        if (valueType->isFloatTy()) typeName = "float";
                        else if (valueType->isDoubleTy()) typeName = "double";
                        else if (valueType->isIntegerTy())
                        {
                            const unsigned bits = valueType->getIntegerBitWidth();
                            typeName = bits == 1 ? "bool" : bits <= 8 ? "i8"
                                : bits <= 16 ? "short" : bits <= 32 ? "int" : "i64";
                        }
                    }
                }
                if (typeName.empty()
                    || (!(!argType.Pointer
                            && CxxImportedEnumElementSpelling(typeName, spelling))
                        && !CxxSpellingForCflatType(typeName, spelling)))
                    return false;
                const std::string parameter = "p" + std::to_string(nextParameter);
                bool usesParameter = true;
                if (argType.Pointer)
                {
                    if (spelling.find('*') == std::string::npos) spelling += " *";
                    if ((argType.PointeeConstBit() || (argType.PointeeConstMask() & 1u) != 0)
                        && !spelling.starts_with("const "))
                        spelling = "const " + spelling;
                    if (argType.IsCxxPointeeVolatile) PrependCv(spelling, "volatile ");
                    child = parameter;
                }
                else if (IsCxxRecord(argType.TypeName))
                {
                    // A class argument binds by reference: clang copies an lvalue, moves an rvalue;
                    // a const rvalue binds `const T&&` and copies.
                    const bool xvalue = argType.IsRvalueRef || argument.IsExplicitMove
                        || IsCxxRvalueReferenceArgument(argument)
                        || (argument.IsRvalue && !argType.IsAlias);
                    const bool isConst = CxxConstReceiverKind(argument) != 0;
                    spelling += xvalue ? (isConst ? " const &&" : " &&") : isConst ? " const &" : " &";
                    child = xvalue ? "std::move(" + parameter + ")" : parameter;
                }
                else if (argType.IsAlias || argType.IsRvalueRef)
                {
                    // A scalar reference result (`T& f()`) stays bound to its referent.
                    spelling += argType.IsRvalueRef ? " &&" : " &";
                    child = argType.IsRvalueRef ? "std::move(" + parameter + ")" : parameter;
                }
                else
                {
                    std::string constant = argument.RareFields.get().CxxImportedLiteral;
                    if (constant.empty())
                        constant = CxxFoldedConstLvalueText(argument, spelling,
                            DirectBraceConstantText(argument, spelling,
                                                    IsNullPointerConstantArgument(argument, true)));
                    usesParameter = constant.empty();
                    // A scalar lvalue stays an lvalue so a `T&` constructor binds the source.
                    if (usesParameter && argument.Storage != nullptr && !argument.IsRvalue
                        && IsProvenCxxScalarLvalue(argument))
                        spelling += " &";
                    child = usesParameter ? parameter : constant;
                }
                if (usesParameter)
                {
                    ++nextParameter;
                    parameterTypes.push_back(std::move(spelling));
                    if (forwarded != nullptr) forwarded->push_back(argument);
                }
            }
            arguments += (arguments.empty() ? "" : ", ") + child;
        }
        expression = construction.CxxDirectConstructionUsesBraces
            ? typeSpelling + "{" + arguments + "}" : typeSpelling + "(" + arguments + ")";
        return true;
}

bool LLVMBackend::CanSpellCxxBraceDeferredConstruction(const NamedVariable& construction)
{
        size_t nextParameter = 1;
        std::vector<std::string> parameterTypes{ std::string() };
        std::string expression;
        std::string error;
        return SpellCxxBraceDeferredConstruction(construction, nextParameter, parameterTypes,
                                                 nullptr, expression, error)
            && error.empty();
}

bool LLVMBackend::IsBareNullptrBraceLiteral(const NamedVariable& element)
{
        const auto& type = element.TypeAndValue;
        return type.TypeName.empty() && !type.Pointer && !type.IsCxxNullptrT
            && !type.IsFunctionPointer && element.LiteralIdentity.empty()
            && element.Storage == nullptr
            && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(element.Primary);
}

// REFFN2: the function every leaf of a `?:` / phi join over functions shares, or nullptr when they differ.
static const llvm::Function* UniformConditionalLeaf(const llvm::Value* value)
{
        const llvm::Function* first = nullptr;
        bool uniform = true;
        std::function<void(const llvm::Value*, int)> walk = [&](const llvm::Value* current, int depth) {
            current = current != nullptr ? current->stripPointerCasts() : nullptr;
            if (current == nullptr || depth > 8 || !uniform) { uniform = false; return; }
            if (const auto* fn = llvm::dyn_cast<llvm::Function>(current))
            {
                if (first == nullptr) first = fn;
                else if (fn->getFunctionType() != first->getFunctionType()) uniform = false;
            }
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                walk(select->getTrueValue(), depth + 1);
                walk(select->getFalseValue(), depth + 1);
            }
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                if (phi->getNumIncomingValues() == 0) { uniform = false; return; }
                for (const llvm::Value* incoming : phi->incoming_values()) walk(incoming, depth + 1);
            }
            else uniform = false;
        };
        walk(value, 0);
        return uniform ? first : nullptr;
}

bool LLVMBackend::CxxConditionalFunctionArms(const llvm::Value* value, std::string& text) const
{
        // `c ? f : g` over named functions: every leaf of the select / phi join is a Function.
        std::vector<std::string> arms;
        bool allFunctions = true;
        auto collect = [&](auto&& self, const llvm::Value* current, int depth) -> void {
            current = current != nullptr ? current->stripPointerCasts() : nullptr;
            if (current == nullptr || depth > 8) { allFunctions = false; return; }
            if (const auto* fn = llvm::dyn_cast<llvm::Function>(current))
            {
                // C++ arms: Itanium (`_Z`) or MS-ABI (`?`) names, demangled to source spelling.
                const std::string symbol = fn->getName().str();
                std::string spelled;
                if (symbol.starts_with("_Z")) spelled = llvm::demangle(symbol);
                else if (symbol.starts_with('?'))
                {
                    int status = 0;
                    std::unique_ptr<char, void (*)(void*)> text(llvm::microsoftDemangle(symbol, nullptr,
                        &status, static_cast<llvm::MSDemangleFlags>(
                            llvm::MSDF_NoCallingConvention | llvm::MSDF_NoAccessSpecifier)), std::free);
                    if (status == llvm::demangle_success && text) spelled = text.get();
                }
                else spelled = SpellFunctionSymbol(*this, symbol);
                // A mangled name that did not demangle is never printed raw; a plain symbol is the source name.
                const bool mangled = symbol.starts_with("_Z") || symbol.starts_with('?');
                if (spelled.empty() || (mangled && spelled == symbol)) spelled = "a C++ function";
                std::string arm = "'" + spelled + "'";
                if (std::find(arms.begin(), arms.end(), arm) == arms.end()) arms.push_back(arm);
            }
            else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(current))
            {
                self(self, select->getTrueValue(), depth + 1);
                self(self, select->getFalseValue(), depth + 1);
            }
            else if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(current))
            {
                if (phi->getNumIncomingValues() == 0) allFunctions = false;
                for (const llvm::Value* incoming : phi->incoming_values())
                    self(self, incoming, depth + 1);
            }
            else allFunctions = false;
        };
        if (value == nullptr || (!llvm::isa<llvm::SelectInst>(value) && !llvm::isa<llvm::PHINode>(value)))
            return false;
        collect(collect, value, 0);
        if (!allFunctions || arms.empty()) return false;
        text = "the conditional over " + arms.front();
        for (size_t i = 1; i < arms.size(); ++i)
            text += (i + 1 == arms.size() ? " and " : ", ") + arms[i];
        return true;
}

bool LLVMBackend::RequestCxxDirectBraceConstructor(
        const std::string& typeName, std::vector<NamedVariable>& elements,
        const std::string& initializerList, bool copyListInit, std::string& wrapperName,
        std::string& error, bool allowIncremental,
        std::vector<size_t>* forwardedElementIndices,
        const std::vector<std::string>* elementTargetTypes,
        std::vector<std::vector<NamedVariable>>* deferredArguments,
        const std::vector<size_t>* elementParameterIndices,
        size_t sourceArgumentCount,
        bool globalReferenceBrace)
{
        error.clear();
        wrapperName.clear();
        if (forwardedElementIndices != nullptr) forwardedElementIndices->clear();
        // The wrapper is spelled for what its call passes: a C++ int prvalue, not the i8 local.
        for (NamedVariable& element : elements) MaterializeCxxInt(element);
        // An overloaded function name element is the one overload the constructors select.
        for (size_t i = 0; i < elements.size(); ++i)
            if (const FunctionSymbol* symbol = CxxCtorOverloadedNameArgument(
                    typeName, elements[i], i, elements.size(), error))
            {
                const TypeAndValue signature = FuncPtrSigOfSymbol(*symbol);
                elements[i].Primary = BareFunctionToThinValue(symbol->Function, &signature);
                elements[i].BaseType = elements[i].Primary->getType();
                elements[i].TypeAndValue = signature;
            }
            else if (!error.empty())
                return false;
        std::string ownerSpelling;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            error = "the C++ class type is not registered";
            return false;
        }
        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        std::vector<size_t> macroGroups;
        for (const auto& element : elements)
        {
            AddCxxFoldedOwnerGroup(element, groupIt->second, macroGroups);
            if (element.IsCxxMacroGlobal && !element.RareFields.get().CxxImportedLiteral.empty())
                if (auto macroGroup = cxxConstantMacroOwnerGroup_.find(element.RareFields.get().CxxImportedLiteral);
                    macroGroup != cxxConstantMacroOwnerGroup_.end()
                    && macroGroup->second != groupIt->second)
                    macroGroups.push_back(macroGroup->second);
            const std::string enumName = ResolveEnumTypeName(element.TypeAndValue.TypeName);
            AddCxxSymbolOwnerGroup(enumName, groupIt->second, macroGroups);
        }
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName, macroGroups);
        if (group.headers.empty())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        // Guardless headers stay incremental too: a request prelude never re-includes a file the
        // live TU already included (UnseenIncludeLines), so a standalone TU would only reparse.
        std::vector<std::string> parameterTypes{ ownerSpelling + " *" };
        std::vector<std::string> elementParameters(elements.size());
        std::vector<size_t> elementParameterTypes(elements.size(), 0);
        std::vector<bool> elementIsFunctionReference(elements.size(), false);
        // BRREF r2: a CFlat pointer converted to a `void *` parameter is passed as a prvalue.
        std::vector<bool> elementVoidPrvalue(elements.size(), false);
        std::vector<TypeAndValue> elementTypes;
        elementTypes.reserve(elements.size());
        for (const auto& element : elements) elementTypes.push_back(element.TypeAndValue);
        auto isEnumElement = [this](const TypeAndValue& type) {
            return !type.ElemPointer && !type.Pointer && !IsCxxRecord(type.TypeName)
                && (type.IsScopedEnum || enumBackingTypes.count(type.TypeName) != 0
                    || !ResolveEnumTypeName(type.TypeName).empty());
        };
        // BRACEGL: a forwarding `T&&` constructor template takes a scalar lvalue element as `T&`.
        const bool forwardingCtor = CxxRecordHasForwardingCtorTemplate(typeName);
        const bool templateLvalueElement = forwardingCtor
            && std::any_of(elements.begin(), elements.end(), [this](const NamedVariable& e) {
                return !e.IsRvalue && e.CxxLvalueKind == 1 && e.Storage != nullptr
                    && !e.TypeAndValue.Pointer && !e.IsExplicitMove
                    && !IsCxxRecord(e.TypeAndValue.TypeName);
            });
        const bool scalarReferenceSet = CxxCtorSetRankedByCflat(typeName, elementTypes, &elements)
            || templateLvalueElement;
        std::string selectedWhy;
        const auto* selectedConstructor =
            SelectCxxConstructor(typeName, elementTypes, selectedWhy, true, &elements);
        const auto* rankedConstructor = scalarReferenceSet ? selectedConstructor : nullptr;
        auto sourceParameterIndex = [&](size_t index) {
            return elementParameterIndices != nullptr && index < elementParameterIndices->size()
                ? (*elementParameterIndices)[index] : index;
        };
        const size_t constructorArgumentCount = sourceArgumentCount != 0
            ? sourceArgumentCount : elements.size();
        std::vector<size_t> constructorArgumentParameterIndices;
        std::vector<bool> constructorOpaquePointerArguments;
        std::vector<std::string> constructorOpaquePointerTypeNames;
        bool constructorArgumentShapesReady = false;
        auto prepareConstructorArgumentShapes = [&](size_t opaqueIndex) {
            if (constructorArgumentShapesReady) return;
            constructorArgumentParameterIndices.resize(elements.size());
            constructorOpaquePointerArguments.resize(elements.size(), false);
            constructorOpaquePointerTypeNames.resize(elements.size());
            for (size_t index = 0; index < elements.size(); ++index)
            {
                constructorArgumentParameterIndices[index] = sourceParameterIndex(index);
                if (index == opaqueIndex)
                    constructorOpaquePointerArguments[index] = true;
                else
                {
                    std::string ignored;
                    constructorOpaquePointerArguments[index] =
                        CxxOpaqueCflatPointerSpelling(elements[index].TypeAndValue, ignored);
                }
                if (constructorOpaquePointerArguments[index])
                    constructorOpaquePointerTypeNames[index] =
                        ResolveTypeAlias(elements[index].TypeAndValue.TypeName);
            }
            constructorArgumentShapesReady = true;
        };
        // FNREFCTOR: with no caller target, the constructor's own `R (&)(A)` parameter types element i.
        auto ctorFunctionRefSpelling = [&](size_t i) -> std::string {
            const size_t parameterIndex = sourceParameterIndex(i);
            if (selectedConstructor == nullptr || parameterIndex + 1 >= selectedConstructor->paramSpellings.size()
                || !CxxBraceFieldIsFunctionReference(selectedConstructor->paramSpellings[parameterIndex + 1]))
                return {};
            return selectedConstructor->paramSpellings[parameterIndex + 1];
        };
        auto rankedParameterSpelling = [&](size_t index, std::string& spelling) {
            const size_t parameterIndex = sourceParameterIndex(index);
            if (selectedConstructor == nullptr
                || parameterIndex + 1 >= selectedConstructor->params.size())
                return false;
            const TypeAndValue& parameter = selectedConstructor->params[parameterIndex + 1];
            if (!RankedCxxParameterBaseSpelling(parameter, spelling)) return false;
            if (parameter.Pointer && !parameter.ElemPointer)
            {
                if (parameter.CxxConstRef()) spelling += " const &";
                else if (parameter.IsRvalueRef) spelling += " &&";
                else if (parameter.IsAlias) spelling += " &";
                else spelling += " *";
            }
            else if (parameter.IsCxxRef())
            {
                if (parameter.CxxConstRef()) spelling += " const &";
                else if (parameter.IsRvalueRef) spelling += " &&";
                else if (parameter.IsAlias) spelling += " &";
            }
            return true;
        };
        // Enum elements carry their enum name; scalars compare by C++ spelling.
        auto elementTypeMatches = [&](size_t index, const TypeAndValue& parameter, std::string& parameterBase) {
            if (!RankedCxxParameterBaseSpelling(parameter, parameterBase)) return false;
            // An enum element carries its enum name (its C++ spelling is the backing integer).
            auto enumNameOf = [&](const TypeAndValue& t) {
                return t.IsScopedEnum || enumBackingTypes.count(t.TypeName) != 0
                    ? t.TypeName : ResolveEnumTypeName(t.TypeName);
            };
            const std::string elementEnum = enumNameOf(elements[index].TypeAndValue);
            const std::string parameterEnum = enumNameOf(parameter);
            if (!elementEnum.empty() || !parameterEnum.empty())
                return !elementEnum.empty() && elementEnum == parameterEnum;
            std::string sourceBase;
            return CxxSpellingForCflatType(elements[index].TypeAndValue.TypeName, sourceBase)
                && SqueezeCxxSpelling(parameterBase) == SqueezeCxxSpelling(sourceBase);
        };
        auto constReferenceParameterForElement = [&](size_t index, TypeAndValue& parameter) {
            if (index >= elements.size()) return false;
            const size_t parameterIndex = sourceParameterIndex(index);
            if (selectedConstructor != nullptr)
            {
                if (parameterIndex + 1 >= selectedConstructor->params.size()) return false;
                parameter = selectedConstructor->params[parameterIndex + 1];
            }
            else if (!GetUniqueCxxConstructorValueParameter(typeName, parameterIndex,
                         constructorArgumentCount, parameter, /*constRef*/ true))
                return false;
            return parameter.IsCxxRef() && parameter.CxxConstRef();
        };
        auto uniqueConstReferenceSpelling = [&](size_t index, std::string& spelling) {
            if (index >= elements.size() || elements[index].IsExplicitMove
                || !IsProvenCxxScalarLvalue(elements[index]))
                return false;
            TypeAndValue parameter;
            std::string parameterBase;
            if (!constReferenceParameterForElement(index, parameter)
                || !elementTypeMatches(index, parameter, parameterBase))
                return false;
            const bool sourceConst = IsCxxConstScalarSource(elements[index])
                || elements[index].TypeAndValue.IsConstObject();
            spelling = (sourceConst ? "const " : "") + parameterBase + " &";
            return true;
        };
        // A mutable T& parameter takes this element.
        auto parameterTakesElement = [&](size_t index, const TypeAndValue& parameter, std::string& parameterBase) {
            if (!parameter.IsCxxRef() || parameter.CxxConstRef() || parameter.IsRvalueRef) return false;
            return elementTypeMatches(index, parameter, parameterBase);
        };
        auto uniqueMutableScalarReferenceSpelling = [&](size_t index, std::string& spelling) {
            const auto* info = GetCxxClassInfoWithConstructors(typeName);
            if (info == nullptr || info->hasCtorTemplate || index >= elements.size()) return false;
            const size_t parameterIndex = elementParameterIndices != nullptr
                && index < elementParameterIndices->size()
                ? (*elementParameterIndices)[index] : index;
            const size_t argumentCount = sourceArgumentCount != 0
                ? sourceArgumentCount : elements.size();
            const CxxClassInfo::Structor* match = nullptr;
            for (const auto& ctor : info->constructors)
            {
                if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
                    || ctor.isCopyCtor || ctor.isMoveCtor || ctor.params.empty())
                    continue;
                const size_t parameterCount = ctor.params.size() - 1;
                // Flat list expansion can exceed the constructor arity; only source slot zero matches.
                if (argumentCount > parameterCount && parameterIndex != 0) continue;
                bool defaultsCover = true;
                for (size_t missing = argumentCount; missing < parameterCount; ++missing)
                    if (missing + 1 >= ctor.defaultArgs.size()
                        || ctor.defaultArgs[missing + 1].kind.empty())
                    {
                        defaultsCover = false;
                        break;
                    }
                if (!defaultsCover) continue;
                // Only a mutable scalar reference can take the lvalue by address; a by-value
                // overload binds a copy, and clang picks between the two inside the wrapper body.
                if (parameterIndex + 1 >= ctor.params.size()) continue;
                const TypeAndValue& candidateParameter = ctor.params[parameterIndex + 1];
                // Only candidates this element can bind count toward uniqueness (clang: an
                // `E2&` candidate is not viable for an `E1` lvalue, so `E1&` is the one pick).
                std::string candidateBase;
                if (!parameterTakesElement(index, candidateParameter, candidateBase)) continue;
                if (match != nullptr) return false;
                match = &ctor;
            }
            if (match == nullptr || parameterIndex + 1 >= match->params.size()) return false;
            std::string parameterBase;
            if (!parameterTakesElement(index, match->params[parameterIndex + 1], parameterBase)) return false;
            spelling = parameterBase + " &";
            return true;
        };
        auto rankedExactReferenceSpelling = [&](size_t index, std::string& spelling) {
            const auto* info = GetCxxClassInfoWithConstructors(typeName);
            if (info == nullptr || info->hasCtorTemplate || index >= elements.size()) return false;
            const size_t parameterIndex = elementParameterIndices != nullptr
                && index < elementParameterIndices->size()
                ? (*elementParameterIndices)[index] : index;
            if (parameterIndex != 0) return false;
            const size_t argumentCount = sourceArgumentCount != 0
                ? sourceArgumentCount : elements.size();
            const CxxClassInfo::Structor* best = nullptr;
            std::vector<CxxConversionRank> bestRanks;
            std::vector<std::string> commonOtherParameters;
            bool hasOtherParameters = false;
            bool ambiguous = false;
            std::vector<NamedVariable> args(1);
            args[0].TypeAndValue.TypeName = typeName;
            args.push_back(elements[index]);
            for (const auto& ctor : info->constructors)
            {
                if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
                    || ctor.isCopyCtor || ctor.isMoveCtor || ctor.params.size() <= 1)
                    continue;
                const size_t parameterCount = ctor.params.size() - 1;
                if (argumentCount > parameterCount || parameterIndex + 1 >= ctor.params.size()) continue;
                bool defaultsCover = true;
                for (size_t missing = argumentCount; missing < parameterCount; ++missing)
                    if (missing + 1 >= ctor.defaultArgs.size()
                        || ctor.defaultArgs[missing + 1].kind.empty())
                    {
                        defaultsCover = false;
                        break;
                    }
                if (!defaultsCover) continue;
                const TypeAndValue& parameter = ctor.params[parameterIndex + 1];
                std::string parameterBase;
                if (!elementTypeMatches(index, parameter, parameterBase)) continue;
                if (!parameter.IsCxxRef()) return false;
                std::vector<std::string> otherParameters;
                for (size_t slot = parameterIndex + 2; slot < ctor.paramSpellings.size(); ++slot)
                    otherParameters.push_back(ctor.paramSpellings[slot]);
                if (!hasOtherParameters)
                {
                    commonOtherParameters = std::move(otherParameters);
                    hasOtherParameters = true;
                }
                else if (otherParameters != commonOtherParameters)
                    return false;
                FunctionSymbol candidate;
                candidate.IsCxx = true;
                candidate.IsMethod = true;
                candidate.UniqueName = ctor.linkageName;
                candidate.Parameters = ctor.params;
                candidate.Parameters[0].TypeName = typeName;
                candidate.Parameters[0].VariableName = "this";
                std::vector<CxxConversionRank> ranks = RankCxxConversionSequences(args, candidate);
                if (ranks.size() < 2 || ranks[1].rank == kCxxNonViableRank || ranks[1].rank < 0)
                    continue;
                ranks.erase(ranks.begin());
                if (best == nullptr)
                {
                    best = &ctor;
                    bestRanks = std::move(ranks);
                    ambiguous = false;
                    continue;
                }
                bool crossing = false;
                const int order = CompareCxxConversionRanks(ranks, bestRanks, crossing);
                if (order == -1)
                {
                    best = &ctor;
                    bestRanks = std::move(ranks);
                    ambiguous = false;
                }
                else if (order == 0 || order == 2 || crossing)
                    ambiguous = true;
            }
            if (best == nullptr || ambiguous || parameterIndex + 1 >= best->paramSpellings.size())
                return false;
            spelling = best->paramSpellings[parameterIndex + 1];
            return CxxBraceFieldIsReference(spelling);
        };
        std::string narrowingChecks;
        std::string init = initializerList;
        // Folded named constants: a static constexpr lvalue keeps the const& tie and clang narrowing.
        std::string constDecls;
        size_t nextParameter = 1;
        auto isBareNullptrLiteral = [](const NamedVariable& element) {
            const auto& type = element.TypeAndValue;
            return type.TypeName.empty() && !type.Pointer && !type.IsCxxNullptrT
                && !type.IsFunctionPointer && element.LiteralIdentity.empty()
                && element.Storage == nullptr
                && llvm::isa_and_nonnull<llvm::ConstantPointerNull>(element.Primary);
        };
        /*
         * BRACEPRV: a class prvalue element `T(args)` deferred by the caller is spelled as that
         * construction inside the brace list, so clang builds it in place (no temporary moved in).
         * Each constructor argument becomes a wrapper parameter in flattened order; the caller
         * passes CxxDirectConstructionArguments flattened the same way.
         */
        std::vector<std::string> deferredInit(elements.size());
        if (deferredArguments != nullptr)
        {
            deferredArguments->clear();
            deferredArguments->resize(elements.size());
        }
        for (size_t i = 0; i < elements.size(); ++i)
        {
            std::string spelling;
            // BRREF r2: a CFlat pointer converted to `void *` is a prvalue, never an lvalue `void *&`.
            bool voidConverted = false;
            const auto& type = elements[i].TypeAndValue;
            const bool scalarElement = !type.ElemPointer && !type.Pointer
                && !IsCxxRecord(type.TypeName) && !type.IsScopedEnum
                && (type.IsInteger() != -1 || type.IsFloatingPoint() != -1);
            std::string targetType = !(scalarReferenceSet && (scalarElement || isEnumElement(type)))
                && elementTargetTypes != nullptr
                && i < elementTargetTypes->size() ? (*elementTargetTypes)[i] : std::string();
            const bool ctorFunctionRef = (targetType.empty() || !CxxBraceFieldIsReference(targetType))
                && !ctorFunctionRefSpelling(i).empty();
            if (ctorFunctionRef) targetType = ctorFunctionRefSpelling(i);
            if (scalarElement && elements[i].CxxBraceInvalidConstant)
            {
                std::string narrowingTarget;
                const char* narrowingRole = "field";
                if (selectedConstructor != nullptr && i + 1 < selectedConstructor->params.size())
                {
                    const TypeAndValue& parameter = selectedConstructor->params[i + 1];
                    if (!parameter.Pointer && !parameter.ElemPointer
                        && !parameter.IsArrayView
                        && (parameter.IsInteger() != -1 || parameter.IsFloatingPoint() != -1))
                    {
                        narrowingTarget = parameter.TypeName;
                        narrowingRole = "parameter";
                    }
                }
                else
                {
                    TypeAndValue parameter;
                    if (GetUniqueCxxConstructorParameter(typeName, i, elements.size(), parameter)
                        && !parameter.Pointer && !parameter.ElemPointer && !parameter.IsArrayView
                        && (parameter.IsInteger() != -1 || parameter.IsFloatingPoint() != -1))
                    {
                        narrowingTarget = parameter.TypeName;
                        narrowingRole = "parameter";
                    }
                    else if (selectedConstructor == nullptr)
                        narrowingTarget = targetType;
                }
                if (!narrowingTarget.empty())
                {
                    CxxBraceArgument elementBrace;
                    elementBrace.elements.push_back(elements[i]);
                    if (!CheckCxxBraceNarrowing(elementBrace, narrowingTarget,
                            DisplayCxxClassName(typeName), narrowingRole, error))
                        return false;
                }
            }
            if (elements[i].IsCxxDirectConstruction)
            {
                if (forwardedElementIndices == nullptr || deferredArguments == nullptr
                    || CxxBraceFieldIsReference(targetType)
                    || !SpellCxxBraceDeferredConstruction(elements[i], nextParameter, parameterTypes,
                           &(*deferredArguments)[i], deferredInit[i], error))
                {
                    if (error.empty())
                        error = "a deferred C++ class element cannot be built in the brace list";
                    return false;
                }
                forwardedElementIndices->push_back(i);
                continue;
            }
            if (elements[i].IsDefaultArgument)
            {
                if (type.TypeName.empty() || !CxxSpellingForCflatType(type.TypeName, spelling))
                {
                    error = std::format("C++ brace-list element type '{}' has no C++ spelling",
                                        DisplayTypeNameForDiagnostic(type.TypeName));
                    return false;
                }
                if (type.Pointer && spelling.find('*') == std::string::npos) spelling += " *";
                if (type.Pointer || type.IsAlias || type.IsRvalueRef
                    || !IsCxxRecord(type.TypeName))
                {
                    error = "a deferred C++ brace default requires a by-value class target";
                    return false;
                }
                const std::string marker = "__cflat_arg_" + std::to_string(i) + "__";
                size_t at = 0;
                const std::string replacement = spelling + "{}";
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), replacement);
                    at += replacement.size();
                }
                continue;
            }
            if (isBareNullptrLiteral(elements[i]))
            {
                const std::string marker = "__cflat_arg_" + std::to_string(i) + "__";
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), "nullptr");
                    at += sizeof("nullptr") - 1;
                }
                continue;
            }
            const bool targetIsReference = CxxBraceFieldIsReference(targetType);
            if (targetIsReference)
            {
                elementIsFunctionReference[i] = CxxBraceFieldIsFunctionReference(targetType);
                // A conditional over template-id arms has no CFlat signature: take it from one leaf's symbol.
                TypeAndValue elementType = type;
                if (elementIsFunctionReference[i] && elements[i].Storage == nullptr
                    && !IsCxxFunctionDesignatorArgument(elements[i]))
                {
                    if (const llvm::Function* leaf = UniformConditionalLeaf(elements[i].Primary))
                        if (const FunctionSymbol* symbol = FindSymbolForFunction(leaf))
                            elementType = FuncPtrSigOfSymbol(*symbol);
                }
                // A stored or call-result C++ function reference (and a function-pointer value clang refuses)
                // is passed as it is and judged by clang, as before FNREFARG; a conditional is not.
                std::string existingArms;
                // A stored CFlat function<> value is refused here; a stored C++ reference or a non-conditional value passes.
                const bool existingFunctionReference = !IsCxxFunctionDesignatorArgument(elements[i])
                    && (elements[i].Storage != nullptr
                        ? (elements[i].TypeAndValue.IsCxxRef() || elements[i].TypeAndValue.IsAlias
                           || !llvm::isa<llvm::AllocaInst>(elements[i].Storage->stripPointerCasts()))
                        : (llvm::isa_and_nonnull<llvm::CallBase>(elements[i].Primary)
                           && !CxxConditionalFunctionArms(elements[i].Primary, existingArms)));
                if (ctorFunctionRef)
                {
                    // FNREFCTOR: the FNREFARG whitelist (named function, stored C++ function reference,
                    // C++ call returning one); a reference to a function pointer is refused, as is a function<>.
                    if (!IsCxxFunctionReferenceArgument(elements[i]))
                    {
                        error = "cannot bind a C++ function reference to a function pointer value; use a named function";
                        return false;
                    }
                    if (IsCxxFunctionDesignatorArgument(elements[i]))
                    {
                        if (!CxxThinFunctionPointerSpelling(elementType, spelling))
                        {
                            error = "a function argument has no C++ spelling";
                            return false;
                        }
                    }
                    else
                    {
                        // The stored or returned code address crosses as the pointer the reference binds.
                        const std::string refToken = targetType.find("(&&)") != std::string::npos
                            ? "(&&)" : "(&)";
                        spelling = targetType;
                        if (size_t ref = spelling.find(refToken); ref != std::string::npos)
                            spelling.replace(ref, refToken.size(), "(*)");
                        spelling = "__typeof__(" + spelling + ")";
                    }
                }
                else if (elementIsFunctionReference[i]
                    && (existingFunctionReference || !CxxThinFunctionPointerSpelling(elementType, spelling)))
                {
                    // A conditional over functions with no single signature has no reference type to bind.
                    std::string arms;
                    if (elements[i].Storage == nullptr && !IsCxxFunctionDesignatorArgument(elements[i])
                        && CxxConditionalFunctionArms(elements[i].Primary, arms))
                    {
                        error = std::format("C++ brace element {} of '{}' cannot bind {}: it has no single "
                            "C++ signature, so use one named function of the field's type",
                            i + 1, DisplayCxxClassName(typeName), arms);
                        return false;
                    }
                    // An existing C++ function reference (no CFlat spelling): bind by reference, clang checks it.
                    elementIsFunctionReference[i] = false;
                    spelling = targetType;
                }
                else if (elementIsFunctionReference[i])
                {
                    // `c ? f : g` over named functions joins designators only (select / phi of functions).
                    auto designatorJoin = [](auto&& self, llvm::Value* value, int depth) -> bool {
                        value = value != nullptr ? value->stripPointerCasts() : nullptr;
                        if (value == nullptr || depth > 8) return false;
                        if (llvm::isa<llvm::Function>(value)) return true;
                        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
                            return self(self, select->getTrueValue(), depth + 1)
                                && self(self, select->getFalseValue(), depth + 1);
                        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
                            return phi->getNumIncomingValues() != 0
                                && std::all_of(phi->incoming_values().begin(), phi->incoming_values().end(),
                                       [&](llvm::Value* incoming) { return self(self, incoming, depth + 1); });
                        return false;
                    };
                    if (!(IsCxxFunctionDesignatorArgument(elements[i])
                            || designatorJoin(designatorJoin, elements[i].Primary, 0))
                        || elements[i].Storage != nullptr)
                    {
                        error = "cannot bind a C++ function reference to a function pointer value; use a named function";
                        return false;
                    }
                }
                else
                    spelling = targetType;
            }
            // A function value (`{fn}`, a function<> slot) is its thin pointer, as a call argument.
            else if (type.IsThinFnPtr() && CxxThinFunctionPointerSpelling(type, spelling)) {}
            // Reject only an unconstrained template whose type parameter appears in this pointer parameter alone.
            // Otherwise leave the void* stand-in to clang for overload resolution.
            else if (CxxOpaqueCflatPointerSpelling(type, spelling))
            {
                const auto rawRecord = cxxRecordEntries_.find(ResolveTypeAlias(typeName));
                if (rawRecord != cxxRecordEntries_.end()
                    && std::any_of(rawRecord->second.ctorTemplates.begin(), rawRecord->second.ctorTemplates.end(),
                        [&](const cflat_cinterop::RawCxxCtorTemplate& ctor) {
                            prepareConstructorArgumentShapes(i);
                            return CxxCtorTemplateDeducesOpaquePointer(ctor, constructorArgumentCount,
                                sourceParameterIndex(i), i, elements[i], copyListInit,
                                constructorArgumentParameterIndices, constructorOpaquePointerArguments,
                                elementTypes, constructorOpaquePointerTypeNames);
                        }))
                {
                    error = std::format("C++ brace-list element type '{}' has no C++ spelling",
                                        DisplayTypeNameForDiagnostic(type.TypeName));
                    return false;
                }
                voidConverted = true;
                elementVoidPrvalue[i] = true;
            }
            else if (type.TypeName.empty()
                || (!(!type.Pointer && !type.ElemPointer
                        && CxxImportedEnumElementSpelling(type.TypeName, spelling))
                    && !CxxSpellingForCflatType(type.TypeName, spelling)))
            {
                error = std::format("C++ brace-list element type '{}' has no C++ spelling",
                                    DisplayTypeNameForDiagnostic(type.TypeName));
                return false;
            }
            if (!targetIsReference && type.Pointer && !type.IsFunctionPointer
                && spelling.find('*') == std::string::npos)
            {
                if (type.ValuePointerDepth() > 1)
                {
                    if (!CxxPointerTypeSpelling(type, spelling))
                    {
                        error = "a C++ brace-list pointer element has no full C++ spelling";
                        return false;
                    }
                }
                else
                    spelling += " *";
            }
            if (targetIsReference)
            {
                elementParameters[i] = "p" + std::to_string(nextParameter++);
                elementParameterTypes[i] = parameterTypes.size();
                parameterTypes.push_back(std::move(spelling));
                if (forwardedElementIndices != nullptr) forwardedElementIndices->push_back(i);
                continue;
            }
            const bool pointerValue = type.Pointer && !voidConverted
                && (!type.IsAlias || type.IsCxxRefToPointer) && !type.IsFunctionPointer;
            const bool pointerXvalue = pointerValue && IsCxxRvalueReferenceArgument(elements[i]);
            if (pointerValue)
            {
                if ((type.PointeeConstBit() || (type.PointeeConstMask() & 1u) != 0)
                    && !spelling.starts_with("const "))
                    spelling = "const " + spelling;
                if (type.IsCxxPointeeVolatile) PrependCv(spelling, "volatile ");
                if (type.IsCxxRefToPointer && type.CxxConstRef() && !pointerXvalue)
                    spelling += " const";
                // A moved const pointer object keeps its top-level const: `T* const&&` (clang picks by it).
                llvm::Value* movedObject = elements[i].RarePtrs.get().CxxMovedPointerObject != nullptr
                    ? elements[i].RarePtrs.get().CxxMovedPointerObject
                    : elements[i].Storage != nullptr && IsCxxMovedScalarObject(elements[i]) ? elements[i].Storage
                    : elements[i].IsExplicitMove ? elements[i].RarePtrs.get().MoveSourceStorage : nullptr;
                const size_t pointerStar = spelling.rfind('*');
                if (pointerXvalue && pointerStar != std::string::npos
                    && (elements[i].IsTopLevelConst || (movedObject != nullptr
                        && CxxPointerObjectIsConst(elements[i], movedObject)))
                    && spelling.find("const", pointerStar) == std::string::npos)
                    spelling.insert(pointerStar + 1, " const");
                // VOLCV/VOLCV4: a const (or const volatile) pointer object keeps its const on the reference.
                if (type.CxxTopLevelVolatile || type.CxxTopLevelConst)
                {
                    const bool constObject = type.CxxTopLevelConst && pointerStar != std::string::npos
                        && spelling.find("const", pointerStar) == std::string::npos;
                    if (constObject) spelling += " const";
                    if (type.CxxTopLevelVolatile) spelling += " volatile";
                }
                spelling += pointerXvalue ? " &&" : " &";
            }
            // A class element binds by reference: clang copies an lvalue, moves an rvalue; a const
            // rvalue (`c ? a + b : a.cref()`) binds `const T&&` and copies.
            else if (!type.Pointer && IsCxxRecord(type.TypeName))
            {
                const bool xvalue = elements[i].IsExplicitMove
                    || IsCxxRvalueReferenceArgument(elements[i]);
                const bool isConst = CxxConstReceiverKind(elements[i]) != 0;
                spelling += xvalue ? (isConst ? " const &&" : " &&") : isConst ? " const &" : " &";
            }
            // A named const scalar binds as `const T&`: clang ties a non-template `const T&` with a `T&&`.
            // A folded const local arrives as a named rvalue with no storage (CallerName names it).
            else if (!type.Pointer && (type.IsInteger() != -1 || type.IsFloatingPoint() != -1)
                     && type.IsConstObject() && !elements[i].IsExplicitMove
                     && (IsProvenCxxScalarLvalue(elements[i])
                         || (elements[i].IsRvalue && elements[i].Storage == nullptr
                             && !elements[i].CallerName.empty())))
                spelling = "const " + spelling + " &";
            // FWDBR r3: `move cx` of a const scalar is a const xvalue (int&& cannot bind it; clang: const T&).
            else if (!type.Pointer && (type.IsInteger() != -1 || type.IsFloatingPoint() != -1)
                     && elements[i].IsExplicitMove && type.IsConstObject())
                spelling = "const " + spelling + " &&";
            // RVMOVE: `move x` binds the caller's object as an xvalue (a T&& parameter writes x).
            else if (IsCxxMovedScalarBraceObject(elements[i]))
                spelling += " &&";
            elementParameters[i] = "p" + std::to_string(nextParameter++);
            elementParameterTypes[i] = parameterTypes.size();
            parameterTypes.push_back(std::move(spelling));
            if (forwardedElementIndices != nullptr) forwardedElementIndices->push_back(i);
        }
        for (size_t i = 0; i < elements.size(); ++i)
        {
            if (elements[i].IsCxxDirectConstruction)
            {
                const std::string marker = "__cflat_arg_" + std::to_string(i) + "__";
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), deferredInit[i]);
                    at += deferredInit[i].size();
                }
                continue;
            }
            if (elements[i].IsDefaultArgument || isBareNullptrLiteral(elements[i])) continue;
            const std::string marker = "__cflat_arg_" + std::to_string(i) + "__";
            const std::string& param = elementParameters[i];
            const auto& type = elements[i].TypeAndValue;
            const bool scalarElement = !type.ElemPointer && !type.Pointer
                && !IsCxxRecord(type.TypeName) && !type.IsScopedEnum
                && (type.IsInteger() != -1 || type.IsFloatingPoint() != -1);
            const bool enumElement = isEnumElement(type);
            if (elementVoidPrvalue[i])
            {
                // A prvalue: the wrapper's named parameter would bind `void *&` as an lvalue.
                const std::string replacement = "static_cast<" + parameterTypes[elementParameterTypes[i]]
                    + ">(" + param + ")";
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), replacement);
                    at += replacement.size();
                }
                continue;
            }
            // A folded const scalar is spelled as a constant, so clang judges its narrowing.
            // CLREF: a const lvalue the chosen `const T&` parameter binds keeps the caller's object.
            bool bindsObject = false;
            if ((scalarElement || enumElement) && IsProvenCxxScalarLvalue(elements[i]))
            {
                std::string referenceSpelling;
                bindsObject = uniqueConstReferenceSpelling(i, referenceSpelling);
            }
            // XHDR: a folded header const bound by a `const T&` of its own type keeps its object (identity):
            // the wrapper takes the object by reference, never a constant it would spell by its C++ name.
            if (!bindsObject && scalarElement && !enumElement && IsCxxFoldedConstObject(elements[i])
                && !elements[i].IsExplicitMove)
            {
                TypeAndValue parameter;
                std::string parameterBase;
                std::string ownBase;
                if (constReferenceParameterForElement(i, parameter)
                    && elementTypeMatches(i, parameter, parameterBase)
                    && CxxSpellingForCflatType(type.TypeName, ownBase) && parameterBase == ownBase)
                {
                    elements[i].Storage = CxxFoldedObjectStorage(elements[i].RarePtrs.get().CxxFoldedConstGlobal);
                    parameterTypes[elementParameterTypes[i]] = "const " + ownBase + " &";
                    bindsObject = true;
                }
            }
            // CLREF r2: a forwarding `T&&` template binds a const lvalue of its own type as `const T&`.
            if (forwardingCtor && elements[i].CxxLvalueKind == 1 && elements[i].Storage != nullptr
                && !elements[i].IsRvalue && type.IsConstObject() && scalarElement && !enumElement)
            {
                std::string ownType;
                if (CxxSpellingForCflatType(type.TypeName, ownType)
                    && parameterTypes[elementParameterTypes[i]] == "const " + ownType + " &")
                    bindsObject = true;
            }
            std::string foldedEnumType;
            const bool foldedImportedEnum = enumElement && !elements[i].IsRvalue
                && elements[i].CxxLvalueKind == 1
                && !IsCxxEnumeratorPrvalueStorage(elements[i].Storage)
                && CxxImportedEnumElementSpelling(type.TypeName, foldedEnumType);
            if (((scalarElement && !enumElement && type.IsInteger() != -1) || foldedImportedEnum)
                && elements[i].ConstFoldInt.has_value()
                && !elements[i].IsExplicitMove && !bindsObject)
            {
                std::string constantType;
                if (foldedImportedEnum)
                    constantType = foldedEnumType;
                else
                    CxxSpellingForCflatType(type.TypeName, constantType);
                if (!constantType.empty())
                {
                    const std::string value = std::to_string(*elements[i].ConstFoldInt);
                    const std::string valueExpression = foldedImportedEnum
                        ? "static_cast<" + constantType + ">(" + value + ")" : value;
                    std::string constant = foldedImportedEnum
                        ? valueExpression : "static_cast<" + constantType + ">(" + value + ")";
                    if (elements[i].CxxLvalueKind == 1)
                    {
                        constant = "cflat_const" + std::to_string(i);
                        constDecls += "static constexpr " + constantType + " " + constant + " = "
                            + valueExpression + "; ";
                    }
                    size_t at = 0;
                    while ((at = init.find(marker, at)) != std::string::npos)
                    {
                        init.replace(at, marker.size(), constant);
                        at += constant.size();
                    }
                    continue;
                }
            }
            std::string targetType = !(scalarReferenceSet && (scalarElement || enumElement))
                && elementTargetTypes != nullptr
                && i < elementTargetTypes->size() ? (*elementTargetTypes)[i] : std::string();
            if ((targetType.empty() || !CxxBraceFieldIsReference(targetType)) && !ctorFunctionRefSpelling(i).empty())
                targetType = ctorFunctionRefSpelling(i);
            if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(elements[i].Storage);
                unnamedEnum != nullptr)
            {
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), *unnamedEnum);
                    at += unnamedEnum->size();
                }
                continue;
            }
            if (CxxBraceFieldIsReference(targetType))
            {
                std::string replacement = param;
                if (elementIsFunctionReference[i])
                    replacement = "(*" + param + ")";
                else if (CxxBraceFieldIsRvalueReference(targetType))
                {
                    const size_t last = targetType.find_last_not_of(" \t\r\n");
                    const size_t first = last != std::string::npos && last > 0
                        ? targetType.find_last_not_of(" \t\r\n", last - 1) : std::string::npos;
                    if (last != std::string::npos && first != std::string::npos
                        && targetType[last] == '&' && targetType[first] == '&')
                    {
                        std::string castType = targetType.substr(0, first);
                        while (!castType.empty()
                            && (castType.back() == ' ' || castType.back() == '\t'
                                || castType.back() == '\r' || castType.back() == '\n'))
                            castType.pop_back();
                        replacement = "static_cast<" + castType + " &&>(" + param + ")";
                    }
                    else
                        replacement = "static_cast<decltype(" + param + ")>(" + param + ")";
                }
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), replacement);
                    at += replacement.size();
                }
                continue;
            }
            const bool pointerValue = type.Pointer
                && (!type.IsAlias || type.IsCxxRefToPointer) && !type.IsFunctionPointer;
            const bool pointerXvalue = pointerValue && IsCxxRvalueReferenceArgument(elements[i]);
            if (!elements[i].TypeAndValue.Pointer && IsCxxRecord(elements[i].TypeAndValue.TypeName))
            {
                const std::string replacement = elements[i].IsRvalue || elements[i].IsExplicitMove
                    ? "std::move(" + param + ")" : param;
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), replacement);
                    at += replacement.size();
                }
                continue;
            }
            // FWDBR r7: a moved const scalar (r3 `const T &&`) stays a const xvalue; clang ranks it,
            // never the CFlat pick (an enum's `E&` candidate cannot bind it).
            if (!pointerValue && elements[i].IsExplicitMove && type.IsConstObject()
                && parameterTypes[elementParameterTypes[i]].starts_with("const ")
                && parameterTypes[elementParameterTypes[i]].ends_with(" &&"))
            {
                const std::string replacement = "static_cast<" + parameterTypes[elementParameterTypes[i]]
                    + ">(" + param + ")";
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), replacement);
                    at += replacement.size();
                }
                continue;
            }
            // A compile-time value element goes in as a typed constant so clang applies list
            // narrowing rules. Reference elements above must use the caller-owned parameter.
            std::string constant = elements[i].RareFields.get().CxxImportedLiteral;
            if (constant.empty())
                constant = CxxFoldedConstLvalueText(elements[i], parameterTypes[elementParameterTypes[i]],
                    DirectBraceConstantText(elements[i], parameterTypes[elementParameterTypes[i]],
                                            IsNullPointerConstantArgument(elements[i], true)));
            if (!constant.empty() && !bindsObject)
            {
                size_t at = 0;
                while ((at = init.find(marker, at)) != std::string::npos)
                {
                    init.replace(at, marker.size(), constant);
                    at += constant.size();
                }
                continue;
            }
            size_t at = 0;
            std::string replacement = param;
            std::string rankedType;
            // A const unnamed-enum lvalue binds `const AT&` as clang ranks it, never the CFlat pick.
            // A folded const local arrives as an rvalue; only an enumerator itself is a prvalue.
            const std::string unnamedEnumType = scalarElement && !elements[i].IsExplicitMove
                    && elements[i].TypeAndValue.IsConstObject()
                    && CxxUnnamedEnumValueSpelling(elements[i]).empty()
                ? CxxUnnamedEnumArgumentTypeSpelling(elements[i]) : std::string();
            if (!unnamedEnumType.empty())
                parameterTypes[elementParameterTypes[i]] = "const " + unnamedEnumType + " &";
            // BRACEGL r2: a scalar lvalue under a forwarding `T&&` template is spelled `T &` of its OWN
            // type, so clang ranks it (short& beats the int promotion; a tie keeps the non-template).
            std::string ownLvalueType;
            // CNARROW: an imported unscoped enum is spelled by its C++ name; its TypeName is the promotion type.
            const bool importedEnumLvalue = enumElement && !type.IsScopedEnum && type.TypeName.find('.') != std::string::npos
                && !CxxEnumPromotedTypeName(type.TypeName).empty();
            if (importedEnumLvalue)
            {
                std::string qualified = ResolveEnumTypeName(type.TypeName);
                for (size_t pos = 0; (pos = qualified.find('.', pos)) != std::string::npos; pos += 2)
                    qualified.replace(pos, 1, "::");
                ownLvalueType = (type.IsConstObject() ? "const " : "") + qualified;
            }
            const bool forwardingLvalue = (scalarElement || enumElement) && forwardingCtor && !elements[i].IsRvalue
                && elements[i].CxxLvalueKind == 1 && elements[i].Storage != nullptr
                && !elements[i].IsExplicitMove
                && (importedEnumLvalue || CxxBraceDeferredParameterSpelling(elements[i].TypeAndValue, ownLvalueType));
            if (forwardingLvalue) rankedType = ownLvalueType + " &";
            // A flattened list cannot tell {lc, {1, 2}} from {lc, 1, 2}: spell the one mutable T&
            // candidate first. The wrapper body re-resolves the real list, so by-value still copies.
            const bool mutableLvalueElement = IsProvenCxxScalarLvalue(elements[i])
                && !IsCxxConstScalarSource(elements[i]);
            // An enum lvalue (plain or scoped) spells its `E&` candidate the same way.
            bool hasRankedType = (scalarElement || enumElement) && unnamedEnumType.empty()
                && (forwardingLvalue
                    || (mutableLvalueElement && uniqueMutableScalarReferenceSpelling(i, rankedType))
                    || (IsProvenCxxScalarLvalue(elements[i])
                        && uniqueConstReferenceSpelling(i, rankedType))
                    || (enumElement && rankedExactReferenceSpelling(i, rankedType))
                    || rankedParameterSpelling(i, rankedType));
            // LVCLV: a mutable `T&` pick cannot bind a const source; clang ranks the `const T&` parameter.
            if (hasRankedType && !elements[i].IsExplicitMove && CxxBraceFieldIsReference(rankedType)
                && !CxxBraceFieldIsRvalueReference(rankedType)
                && !CxxSpellingHasTopLevelConst(RankedReferentSpelling(rankedType))
                && (IsCxxConstScalarSource(elements[i]) || type.IsConstObject()))
                hasRankedType = false;
            if (hasRankedType)
            {
                // BRACEGL: a forwarding `T&&` constructor template takes an lvalue element as `T&`.
                if (forwardingCtor && !elements[i].IsRvalue && elements[i].CxxLvalueKind == 1
                    && elements[i].Storage != nullptr)
                {
                    if (rankedType.ends_with(" &&")) rankedType.resize(rankedType.size() - 2);
                    else if (rankedType.find('&') == std::string::npos) rankedType += " &";
                }
                // BRACEGL: a const lvalue reference also binds the caller's object (address identity).
                const bool lvalueReference = CxxBraceFieldIsReference(rankedType)
                    && !CxxBraceFieldIsRvalueReference(rankedType);
                if (lvalueReference && elements[i].Storage != nullptr
                    && !elements[i].IsRvalue && !elements[i].IsExplicitMove)
                    parameterTypes[elementParameterTypes[i]] = rankedType;
                if (scalarReferenceSet && scalarElement)
                {
                    // Ruling (MIX18 r3): list-init judges the ORIGINAL scalar argument for narrowing.
                    narrowingChecks += "(void)[&]() { " + RankedReferentSpelling(rankedType) + " narrowed"
                        + std::to_string(i) + "{ " + param + " }; }; ";
                }
                if (scalarReferenceSet || (enumElement && CxxBraceFieldIsReference(rankedType)))
                {
                    replacement = "static_cast<" + rankedType + ">( " + param + " )";
                }
            }
            // RVBR: a prvalue scalar is an xvalue in the wrapper body, so `T&` cannot bind it (clang).
            const std::string scalarSpelling = parameterTypes[elementParameterTypes[i]];
            const bool scalarPlain = scalarElement && scalarSpelling.find('&') == std::string::npos;
            const bool scalarPrvalue = scalarPlain && elements[i].IsRvalue && !elements[i].IsExplicitMove
                && !(elements[i].Storage == nullptr && !elements[i].CallerName.empty()
                     && type.IsConstObject());
            // An explicit move travels by value (a copy); the body hands it over as an xvalue.
            // LVCLV: an enumerator is a prvalue in C++, so a by-value enum parameter goes in as an xvalue.
            const bool enumeratorPrvalue = enumElement && !elements[i].IsExplicitMove
                && scalarSpelling.find('&') == std::string::npos && elements[i].Storage != nullptr
                && IsCxxEnumeratorPrvalueStorage(elements[i].Storage);
            if (scalarPrvalue || enumeratorPrvalue || (scalarPlain && elements[i].IsExplicitMove))
                replacement = "static_cast<" + scalarSpelling + " &&>(" + param + ")";
            else if ((scalarElement || type.IsScopedEnum) && IsCxxMovedScalarBraceObject(elements[i])
                     && scalarSpelling.ends_with(" &&"))
                replacement = "static_cast<" + scalarSpelling + ">(" + param + ")";
            if (pointerXvalue)
            {
                std::string castType = parameterTypes[elementParameterTypes[i]];
                castType.resize(castType.size() - 3);
                replacement = "static_cast<" + castType + " &&>(" + param + ")";
            }
            while ((at = init.find(marker, at)) != std::string::npos)
            {
                init.replace(at, marker.size(), replacement);
                at += replacement.size();
            }
        }
        // `T v = {..}` is copy-list-init: a never-called lambda makes clang refuse an explicit
        // selected constructor there, while the placement new below stays direct-list-init.
        const std::string copyCheck = copyListInit
            ? "(void)[&]() -> " + ownerSpelling + " { return " + init + "; }; " : std::string();
        const std::string key = typeName + "|direct-brace|"
            + (copyListInit ? "copy|" : "direct|") + (globalReferenceBrace ? "global|" : "")
            + init + "|" + constDecls + "|" + narrowingChecks
            + [&] { std::string k; for (const auto& p : parameterTypes) k += "|" + p; return k; }();
        wrapperName = std::format("__cflat_dbrace_{:016x}", HashWrapperKey(key));
        cxxDiagnosticWrappers_[wrapperName] = { DisplayCxxClassName(typeName), typeName };
        // push/pop: a group's live TU parses every later request after this one.
        std::string source = "#include <new>\n#include <utility>\n"
            "#pragma clang diagnostic push\n"
            "#pragma clang diagnostic error \"-Wc++11-narrowing\"\n";
        // A global outlives the wrapper: a temporary bound to its reference member dangles.
        if (globalReferenceBrace)
            source += "#pragma clang diagnostic error \"-Wdangling-field\"\n";
        source += "extern \"C\" void " + wrapperName + "(";
        for (size_t i = 0; i < parameterTypes.size(); ++i)
        {
            if (i != 0) source += ", ";
            source += CxxNamedParameter(parameterTypes[i], "p" + std::to_string(i));
        }
        // `::new`: a class-scope operator new would hide the global placement form.
        source += ") { " + constDecls + narrowingChecks + copyCheck + "::new ((void*)p0) " + ownerSpelling + init
            + "; }\n#pragma clang diagnostic pop\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "DIRECT_BRACE_CTOR",
                                        bound, wrapperError, /*persistOnSuccess*/ true,
                                        allowIncremental))
        {
            if (globalReferenceBrace
                && wrapperError.find("temporary bound to reference member") != std::string::npos)
            {
                error = std::format("cannot initialize global C++ aggregate '{}': a reference member binds "
                                    "to a temporary object that does not live as long as the global (clang: {})",
                                    DisplayCxxClassName(typeName), FirstCxxErrorLine(wrapperError));
                return false;
            }
            // A paren initializer (`T(f(args))`) is no brace call.
            error = std::format("C++ {}constructor call '{}' does not match (clang: {})",
                                initializerList.starts_with("(") ? "" : "brace ",
                                DisplayCxxClassName(typeName), FirstCxxErrorLine(wrapperError));
            return false;
        }
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, group.headers.front());
        bool registered = false;
        if (auto it = functionTable.find(wrapperName); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                { registered = true; break; }
        if (!registered)
        {
            error = "the generated C++ direct-brace constructor wrapper could not be registered";
            return false;
        }
        return true;
}

bool LLVMBackend::EmitCxxInitializerListOverArray(const std::string& listTypeName,
                                                  const std::string& elementSpelling,
                                                  const std::string& elementTypeName,
                                                  llvm::Value* listSlot, llvm::Value* data,
                                                  size_t count, std::string& error)
{
        std::string listSpelling;
        if (!CxxSpellingForCflatType(listTypeName, listSpelling)
            || elementSpelling.empty())
        {
            error = "the C++ initializer_list type is not registered";
            return false;
        }
        auto groupIt = cxxTypeOwnerGroup_.find(elementTypeName);
        CxxRequestGroup group;
        if (groupIt != cxxTypeOwnerGroup_.end())
            group = MakeCxxClassRequestGroup(groupIt->second, elementTypeName);
        else
        {
            for (const auto& [name, overloads] : functionTable)
            {
                auto owner = cxxFunctionOwnerGroup_.find(name);
                if (owner == cxxFunctionOwnerGroup_.end()) continue;
                bool consumesList = false;
                for (const auto& overload : overloads)
                    for (const auto& parameter : overload.Parameters)
                    {
                        std::string parameterSpelling;
                        if (CxxSpellingForCflatType(parameter.TypeName, parameterSpelling)
                            && CxxBraceContainerKindOf(parameterSpelling)
                                == CxxBraceContainerKind::InitializerList
                            && CxxBraceTargetElementSpelling(parameterSpelling) == elementSpelling)
                        {
                            consumesList = true;
                            break;
                        }
                    }
                if (consumesList)
                {
                    group = MakeCxxClassRequestGroup(owner->second, elementTypeName);
                    break;
                }
            }
            if (group.headers.empty() && !cxxImportGroups_.empty())
                group = MakeCxxRequestGroup(0, {});
        }
        if (group.headers.empty() && !cxxImportGroups_.empty())
        {
            error = "the C++ initializer_list import group is unavailable";
            return false;
        }
        const std::string body = CxxInitializerListOverStorage(listSpelling, "__cflat_il", "p1", count);
        const std::string wrapperName = std::format("__cflat_ilst_{:016x}",
            HashWrapperKey("il-local|" + listSpelling + "|" + elementSpelling + body));
        cxxDiagnosticWrappers_[wrapperName] = { DisplayCxxClassName(listTypeName), listTypeName };
        const std::string source = "#include <initializer_list>\n#include <new>\n"
            "extern \"C\" __attribute__((weak)) void " + wrapperName + "(" + listSpelling + " * p0, const "
            + elementSpelling + " * p1) noexcept { " + body + "new (p0) " + listSpelling
            + "(__cflat_il); }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, source, wrapperName, "BRACE_CTOR", bound, wrapperError))
        {
            error = std::format("C++ initializer_list '{}' cannot be built over its backing (clang: {})",
                                DisplayCxxClassName(listTypeName), FirstCxxErrorLine(wrapperError));
            return false;
        }
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, group.headers.empty() ? wrapperName : group.headers.front());
        NamedVariable self;
        self.Primary = listSlot;
        self.BaseType = listSlot->getType();
        self.TypeAndValue.TypeName = listTypeName;
        self.TypeAndValue.Pointer = true;
        self.IsRvalue = true;
        NamedVariable storage;
        storage.Primary = data;
        storage.BaseType = data->getType();
        storage.TypeAndValue.TypeName = elementTypeName;
        storage.TypeAndValue.Pointer = true;
        storage.IsRvalue = true;
        CreateOverloadedFunctionCall(wrapperName, { self, storage });
        return true;
}

bool LLVMBackend::EmitCxxBraceElementToSlot(const NamedVariable& source,
                                           const std::string& elementType,
                                           llvm::Value* destination,
                                           const char* context,
                                           std::string& error,
                                           bool registerDestinationDtor)
{
        if (destination == nullptr || elementType.empty()) return false;
        const std::string resolvedElementType = ResolveTypeAlias(elementType);
        const std::string resolvedSourceType = ResolveTypeAlias(source.TypeAndValue.TypeName);
        const bool sameClass = !source.TypeAndValue.Pointer && !source.TypeAndValue.ElemPointer
            && !resolvedSourceType.empty() && resolvedSourceType == resolvedElementType;
        if (source.IsCxxDirectConstruction && !sameClass
            && !source.TypeAndValue.TypeName.empty()
            && IsCxxRecord(source.TypeAndValue.TypeName))
        {
            TypeAndValue sourceType;
            sourceType.TypeName = source.TypeAndValue.TypeName;
            auto* sourceTy = GetType(sourceType);
            if (sourceTy == nullptr || !sourceTy->isSized())
            {
                error = std::format("C++ brace-list source type '{}' has no class layout",
                                    DisplayCxxClassName(sourceType.TypeName));
                return false;
            }
            auto* sourceSlot = AllocaAtEntry(sourceTy, nullptr, "cxx.brace.source",
                GetEffectiveAlignmentForType(sourceType.TypeName, sourceTy));
            if (!EmitCxxBraceElementToSlot(source, sourceType.TypeName, sourceSlot,
                    "to preserve a converted brace-list source temporary", error))
                return false;
            NamedVariable materialized;
            materialized.TypeAndValue = source.TypeAndValue;
            materialized.Primary = builder->CreateLoad(sourceTy, sourceSlot, "cxx.brace.source.value");
            materialized.BaseType = sourceTy;
            materialized.Storage = sourceSlot;
            materialized.IsRvalue = true;
            materialized.IsExplicitMove = true;
            if (!EmitCxxBraceElementToSlot(materialized, elementType, destination, context,
                                           error, false))
                return false;
            return true;
        }
        TypeAndValue elementTypeValue;
        elementTypeValue.TypeName = elementType;
        auto* elementTy = GetType(elementTypeValue);
        if (sameClass && !source.IsCxxDirectConstruction)
        {
            if (source.Storage != nullptr)
            {
                if (!EmitCxxCopyOrMoveConstruct(elementType, destination, source.Storage,
                        source.IsExplicitMove || source.IsRvalue, context))
                    return false;
                if (registerDestinationDtor && IsForeignNontrivialCxxClass(elementType))
                    RegisterOwnedStructTemp(destination, elementType);
                return true;
            }
            if (source.IsRvalue && source.Primary != nullptr
                && source.Primary->getType() == elementTy && elementTy->isStructTy()
                && HasTrivialCxxDtor(elementType))
            {
                builder->CreateStore(source.Primary, destination);
                return true;
            }
            error = std::format("cannot construct C++ brace-list element '{}' in its backing slot",
                                DisplayCxxClassName(elementType));
            return false;
        }

        std::vector<NamedVariable> constructorArguments;
        std::string initializer;
        bool copyListInit = true;
        if (source.IsCxxDirectConstruction
            && (sameClass || source.TypeAndValue.TypeName.empty()))
        {
            constructorArguments = source.RareFields.get().CxxDirectConstructionArguments;
            const char* open = source.CxxDirectConstructionUsesBraces ? "{" : "(";
            const char* close = source.CxxDirectConstructionUsesBraces ? "}" : ")";
            initializer = open;
            for (size_t i = 0; i < constructorArguments.size(); ++i)
            {
                if (i != 0) initializer += ", ";
                initializer += "__cflat_arg_" + std::to_string(i) + "__";
            }
            initializer += close;
            copyListInit = source.CxxDirectConstructionCopyListInit;
        }
        else
        {
            constructorArguments.push_back(source);
            initializer = "(__cflat_arg_0__)";
        }
        for (auto& argument : constructorArguments)
            if (argument.TypeAndValue.TypeName.empty()
                && !argument.TypeAndValue.Pointer && !argument.TypeAndValue.ElemPointer)
            {
                llvm::Type* valueType = argument.Primary != nullptr
                    ? argument.Primary->getType() : argument.BaseType;
                    std::string inferred = !argument.LiteralIdentity.empty()
                    ? argument.LiteralIdentity.get() : CxxArithIdentityForArgument(argument, valueType);
                    if (inferred.empty())
                        inferred = DeclaredPrimitiveIdentityForCxxArgument(argument, valueType);
                if (!inferred.empty()) argument.TypeAndValue.TypeName = std::move(inferred);
            }

        std::string wrapperName;
        std::vector<size_t> forwarded;
        std::vector<std::vector<NamedVariable>> deferredArguments;
        if (!RequestCxxDirectBraceConstructor(elementType, constructorArguments, initializer,
                copyListInit, wrapperName, error, true, &forwarded, nullptr, &deferredArguments))
        {
            if (error.empty())
                error = std::format("cannot construct C++ brace-list element '{}' in its backing slot",
                                    DisplayCxxClassName(elementType));
            return false;
        }
        NamedVariable self;
        self.Primary = destination;
        self.BaseType = destination->getType();
        self.TypeAndValue.TypeName = elementType;
        self.TypeAndValue.Pointer = true;
        self.IsRvalue = true;
        std::vector<NamedVariable> wrapperArguments;
        wrapperArguments.reserve(forwarded.size() + 1);
        wrapperArguments.push_back(std::move(self));
        for (size_t index : forwarded)
        {
            if (index >= constructorArguments.size())
            {
                error = "the generated C++ brace constructor has an unexpected parameter layout";
                return false;
            }
            if (constructorArguments[index].IsCxxDirectConstruction)
            {
                if (index >= deferredArguments.size())
                {
                    error = "the generated C++ brace constructor has an unexpected parameter layout";
                    return false;
                }
                wrapperArguments.insert(wrapperArguments.end(), deferredArguments[index].begin(),
                                        deferredArguments[index].end());
            }
            else
                wrapperArguments.push_back(constructorArguments[index]);
        }
        CreateOverloadedFunctionCall(wrapperName, wrapperArguments);
        if (registerDestinationDtor && IsForeignNontrivialCxxClass(elementType))
            RegisterOwnedStructTemp(destination, elementType);
        return true;
}

bool LLVMBackend::CxxCtorForwardsScalarReference(const std::string& typeName,
                                                 const std::vector<TypeAndValue>& argTypes) const
{
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr || argTypes.empty()) return false;
        auto scalar = [&](const TypeAndValue& t) {
            return !t.ElemPointer && !IsCxxRecord(t.TypeName) && !t.IsScopedEnum
                && (t.IsInteger() != -1 || t.IsFloatingPoint() != -1);
        };
        for (const auto& c : info->constructors)
        {
            if (c.params.size() < argTypes.size() + 1) continue;
            for (size_t i = 0; i < argTypes.size(); ++i)
            {
                const TypeAndValue& want = c.params[i + 1];
                const TypeAndValue& got = argTypes[i];
                if (got.Pointer || !scalar(got)) continue;
                if (want.Pointer && !want.IsCxxRefToPointer
                    && (want.IsAlias || want.IsRvalueRef || want.CxxConstRef()) && scalar(want))
                    return true;
            }
        }
        return false;
}

bool LLVMBackend::CxxCtorHasConstScalarReference(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes) const
{
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr || argTypes.empty()) return false;
        // A constructor template or a C `...` constructor takes part in ranking only clang performs.
        if (auto raw = cxxRecordEntries_.find(typeName); raw != cxxRecordEntries_.end())
        {
            if (!raw->second.ctorTemplates.empty()) return false;
            for (const auto& member : Pin(raw->second.members))
                if (member.kind == cflat_cinterop::RawCxxMember::Constructor && member.variadic) return false;
        }
        auto enumIdentity = [&](const TypeAndValue& t) {
            std::string name = ResolveEnumTypeName(t.TypeName);
            if (name.empty() && (t.IsScopedEnum || enumBackingTypes.count(t.TypeName) != 0))
                name = t.TypeName;
            return name.empty() ? name : ResolveTypeAlias(name);
        };
        auto scalar = [&](const TypeAndValue& t) {
            return !t.ElemPointer && !IsCxxRecord(t.TypeName)
                && (!enumIdentity(t).empty() || (t.IsInteger() != -1 || t.IsFloatingPoint() != -1));
        };
        for (const auto& c : info->constructors)
        {
            if (c.params.size() < argTypes.size() + 1) continue;
            for (size_t i = 0; i < argTypes.size(); ++i)
            {
                const TypeAndValue& want = c.params[i + 1];
                const TypeAndValue& got = argTypes[i];
                if (!got.Pointer && scalar(got) && want.Pointer && want.CxxConstRef()
                    && !want.IsCxxRefToPointer && scalar(want))
                {
                    const std::string gotEnum = enumIdentity(got);
                    const std::string wantEnum = enumIdentity(want);
                    if (gotEnum.empty() == wantEnum.empty()
                        && (gotEnum.empty() || gotEnum == wantEnum))
                        return true;
                }
            }
        }
        return false;
}

// BRACEGL: a class with a constructor template taking a `T&&` (forwarding) parameter.
bool LLVMBackend::CxxRecordHasForwardingCtorTemplate(const std::string& typeName) const
{
        const auto record = cxxRecordEntries_.find(ResolveTypeAlias(typeName));
        if (record == cxxRecordEntries_.end()) return false;
        return std::any_of(record->second.ctorTemplates.begin(), record->second.ctorTemplates.end(),
            [](const cflat_cinterop::RawCxxCtorTemplate& ctor) {
                return std::any_of(ctor.paramTypes.begin(), ctor.paramTypes.end(),
                    [](const std::string& param) { return param.ends_with("&&"); });
            });
}

bool LLVMBackend::CxxCtorSetRankedByCflat(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes,
        const std::vector<NamedVariable>* argVars) const
{
        return CxxCtorHasConstScalarReference(typeName, argTypes)
            && (argVars == nullptr || !CxxCtorSetRequiresNarrowing(typeName, argVars));
}

std::string LLVMBackend::CxxCtorConstScalarReferenceError(
        const std::string& typeName, const std::vector<NamedVariable>& arguments,
        bool allowExplicit, bool /*listInit*/) const
{
        if (arguments.empty()) return {};
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr) return {};
        const auto record = cxxRecordEntries_.find(typeName);
        if (record != cxxRecordEntries_.end()
            && (!record->second.ctorTemplates.empty()
                || std::any_of(record->second.members.begin(), record->second.members.end(),
                    [](const cflat_cinterop::RawCxxMember& member) {
                        return member.kind == cflat_cinterop::RawCxxMember::Constructor
                            && member.variadic;
                    })))
            return {};
        /*
         * CONSTREST: a moved const pointer object binds no non-const `T*&&`. The listed selection
         * takes no pointer rvalue reference, so judge it when one constructor alone takes a pointer there.
         */
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            if (!arguments[i].IsExplicitMove || !arguments[i].TypeAndValue.Pointer) continue;
            const CxxClassInfo::Structor* taker = nullptr;
            size_t takers = 0;
            for (const auto& ctor : info->constructors)
            {
                if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
                    || (ctor.isExplicit && !allowExplicit) || ctor.params.size() < arguments.size() + 1)
                    continue;
                bool defaultsCoverRest = true;
                for (size_t j = arguments.size() + 1; j < ctor.params.size(); ++j)
                    if (j >= ctor.defaultArgs.size() || ctor.defaultArgs[j].kind.empty())
                        defaultsCoverRest = false;
                // Only a plain non-bool scalar provably refuses a pointer; bool and a class (converting ctor) may take it.
                const TypeAndValue& want = ctor.params[i + 1];
                if (!defaultsCoverRest || (!want.Pointer && !IsCxxRecord(ResolveTypeAlias(want.TypeName))
                        && want.TypeName != "bool"))
                    continue;
                ++takers;
                taker = &ctor;
            }
            if (takers != 1) continue;
            FunctionSymbol candidate;
            candidate.IsCxx = true;
            candidate.IsMethod = true;
            candidate.UniqueName = taker->linkageName;
            candidate.Parameters = taker->params;
            candidate.Parameters[0].TypeName = typeName;
            candidate.Parameters[0].VariableName = "this";
            if (CxxPointerRvalueReferenceDropsConst(candidate, i + 1, arguments[i]) == 2)
                return std::format("argument {} of C++ constructor '{}': binding drops 'const' qualifier "
                                   "for reference type '{}&&'", i + 1, DisplayCxxClassName(typeName),
                                   CxxPointerRvalueReferentSpelling(candidate, i + 1));
        }
        // A const scalar lvalue, or its `move` (CONSTMV: a const xvalue drops const at a `T&&`).
        auto constScalarObject = [&](const NamedVariable& argument) {
            return IsCxxConstScalarSource(argument) && !argument.TypeAndValue.Pointer
                && !argument.TypeAndValue.ElemPointer
                && (IsProvenCxxScalarLvalue(argument) || IsCxxMovedScalarObject(argument)
                    || IsCxxFoldedConstObject(argument));
        };
        bool hasConstScalarLvalue = false;
        for (const NamedVariable& argument : arguments)
            if (constScalarObject(argument))
                hasConstScalarLvalue = true;
        if (!hasConstScalarLvalue) return {};

        auto select = [&](const std::vector<NamedVariable>& args) {
            std::vector<TypeAndValue> types;
            types.reserve(args.size());
            for (const NamedVariable& arg : args) types.push_back(arg.TypeAndValue);
            std::string why;
            return SelectCxxConstructorListed(typeName, types, why,
                /*allowNumericConversions*/ true, &args, allowExplicit);
        };
        std::vector<NamedVariable> mutableArguments = arguments;
        for (NamedVariable& argument : mutableArguments)
            if (constScalarObject(argument))
            {
                argument.Primary = nullptr;
                argument.Storage = nullptr;
                argument.IsTopLevelConst = false;
                argument.IsRvalue = false;
                argument.TypeAndValue.SetCxxConstRef(false);
                argument.TypeAndValue.ConstMask &= ~1u;
                argument.TypeAndValue.IsAlias = true;
                // LVPAREN: selection drops a mutable `T&` for a folded const global; this copy must not.
                if (argument.RarePtrs.engaged()) argument.RarePtrs.mut().CxxFoldedConstGlobal = nullptr;
            }
        const CxxClassInfo::Structor* constructor = select(arguments);
        if (constructor == nullptr) constructor = select(mutableArguments);
        if (constructor == nullptr || constructor->isDeleted
            || constructor->access != cflat_cinterop::AccessPublic
            || constructor->params.empty())
            return {};
        // Implicit scalar conversion: an enum parameter takes only that enum, a scoped enum converts to nothing
        // else. Narrowing in a braced list is not judged here (constants may fit), so it counts as converting.
        auto implicitlyConverts = [&](const TypeAndValue& from, const TypeAndValue& to) {
            const std::string fromEnum = ResolveEnumTypeName(from.TypeName);
            const std::string toEnum = ResolveEnumTypeName(to.TypeName);
            const bool fromIsEnum = from.IsScopedEnum || !fromEnum.empty();
            const bool toIsEnum = to.IsScopedEnum || !toEnum.empty();
            if (toIsEnum) return fromIsEnum && (fromEnum.empty() ? from.TypeName : fromEnum)
                == (toEnum.empty() ? to.TypeName : toEnum);
            if (from.IsScopedEnum) return false;
            if (from.TypeName == to.TypeName) return true;
            const bool fromArithmetic = fromIsEnum || from.IsInteger() != -1 || from.IsFloatingPoint() != -1;
            const bool toArithmetic = to.TypeName == "bool" || to.IsInteger() != -1 || to.IsFloatingPoint() != -1;
            return fromArithmetic && toArithmetic;
        };
        // Another constructor that takes every const scalar lvalue keeps const: clang picks it, so no error here.
        for (const auto& other : info->constructors)
        {
            if (&other == constructor || other.isDeleted || other.access != cflat_cinterop::AccessPublic
                || (other.isExplicit && !allowExplicit) || other.params.size() < arguments.size() + 1)
                continue;
            bool defaultsCoverRest = true;
            for (size_t j = arguments.size() + 1; j < other.params.size(); ++j)
                if (j >= other.defaultArgs.size() || other.defaultArgs[j].kind.empty())
                    defaultsCoverRest = false;
            if (!defaultsCoverRest) continue;
            FunctionSymbol alternative;
            alternative.IsCxx = true;
            alternative.IsMethod = true;
            alternative.UniqueName = other.linkageName;
            alternative.Parameters = other.params;
            alternative.Parameters[0].TypeName = typeName;
            alternative.Parameters[0].VariableName = "this";
            bool keepsConst = true;
            for (size_t i = 0; i < arguments.size() && keepsConst; ++i)
            {
                const NamedVariable& argument = arguments[i];
                if (!constScalarObject(argument))
                    continue;
                const TypeAndValue& want = other.params[i + 1];
                // A `const T&&` keeps the const of a moved object (its spelling says so).
                const bool constRvalueReference = want.IsRvalueRef && i + 1 < other.paramSpellings.size()
                    && (CxxSpellingCv(other.paramSpellings[i + 1]) & 1) != 0;
                keepsConst = !IsCxxRecord(want.TypeName) && !want.ElemPointer
                    && (!want.Pointer || want.CxxConstRef() || constRvalueReference)
                    && !CxxScalarReferenceDropsConst(alternative, i + 1, argument)
                    && implicitlyConverts(argument.TypeAndValue, want);
            }
            if (keepsConst) return {};
        }
        FunctionSymbol candidate;
        candidate.IsCxx = true;
        candidate.IsMethod = true;
        candidate.UniqueName = constructor->linkageName;
        candidate.Parameters = constructor->params;
        candidate.Parameters[0].TypeName = typeName;
        candidate.Parameters[0].VariableName = "this";
        for (size_t i = 0; i < arguments.size() && i + 1 < candidate.Parameters.size(); ++i)
            if (CxxScalarReferenceDropsConst(candidate, i + 1, arguments[i]))
            {
                TypeAndValue referent = ScalarArgumentReferent(candidate.Parameters[i + 1]);
                referent.DropCxxRef();
                referent.IsAlias = false;
                const std::string type = SpellType(*this, referent);
                return std::format("argument {} of C++ constructor '{}': binding drops 'const' qualifier "
                                   "for reference type '{}{}'",
                                   i + 1, DisplayCxxClassName(typeName),
                                   type.empty() ? referent.TypeName : type,
                                   candidate.Parameters[i + 1].IsRvalueRef ? "&&" : "&");
            }
        return {};
}

/*
 * Ruling 2026-09-04: no implicit narrowing at a call argument (int -> bool the one exception), also
 * where clang accepts. A clang-resolved constructor call is judged on the constructor C++ selects:
 * the listed candidates are ranked by [over.match.best] (the free-function ranking), and when one
 * wins outright, each scalar argument's conversion into its parameter (for a const T& parameter,
 * the materialized temporary's) goes through the scalar table. Empty when nothing narrows or the
 * ranking cannot decide (a template, variadic, inherited or unranked candidate, a tie); clang then
 * resolves and CxxCtorSetRequiresNarrowing stays the guard.
 */
std::string LLVMBackend::CxxCtorSelectedNarrowingError(const std::string& typeName,
                                                       const std::vector<NamedVariable>& argVars,
                                                       bool floatToIntegerOnly)
{
        if (argVars.empty()) return {};
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr) return {};
        const auto raw = cxxRecordEntries_.find(typeName);
        // A constructor template is no listed candidate (deduction and constraints decide it): clang's
        // pick is read back instead (CTORVIAB). The float-to-integer variant stays listed-only.
        if (info->hasCtorTemplate || (raw != cxxRecordEntries_.end() && !raw->second.ctorTemplates.empty()))
            return floatToIntegerOnly ? std::string() : CxxCtorTemplatePickNarrowingError(typeName, argVars);
        if (raw == cxxRecordEntries_.end()) return {};
        for (const auto& member : Pin(raw->second.members))
            if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                && (member.variadic || member.requiresConstructorWrapper))
                return {};
        const auto isPointerArg = [](const NamedVariable& arg) {
            return arg.TypeAndValue.Pointer || arg.TypeAndValue.ElemPointer || arg.IsStringLiteral;
        };
        // The value a scalar reference parameter binds, `const T&` included.
        const auto referent = [](TypeAndValue param) {
            if (param.Pointer && !param.ElemPointer && !param.IsCxxRefToPointer && param.CxxConstRef())
                param.IsAlias = true;
            return ScalarArgumentReferent(param);
        };
        struct Ranked
        {
            const CxxClassInfo::Structor* ctor = nullptr;
            std::vector<CxxConversionRank> ranks;
        };
        std::vector<Ranked> viable;
        for (const CxxClassInfo::Structor& ctor : info->constructors)
        {
            // A copy/move constructor takes a scalar only through a user-defined conversion,
            // which never outranks a standard one. A deleted candidate still competes.
            if (ctor.params.empty() || ctor.isCopyCtor || ctor.isMoveCtor) continue;
            const size_t paramCount = ctor.params.size() - 1;
            if (argVars.size() > paramCount) continue;
            bool fits = true;
            for (size_t i = argVars.size(); fits && i < paramCount; ++i)
                fits = i + 1 < ctor.defaultArgs.size() && !ctor.defaultArgs[i + 1].kind.empty();
            for (size_t i = 0; fits && i < argVars.size(); ++i)
            {
                const bool pointerParam = referent(ctor.params[i + 1]).Pointer;
                fits = pointerParam == isPointerArg(argVars[i])
                    || (pointerParam && IsNullPointerConstantArgument(argVars[i], true));
            }
            if (!fits) continue;
            FunctionSymbol sym;
            sym.IsCxx = true;
            sym.IsMethod = true;
            sym.UniqueName = ctor.linkageName;
            sym.Parameters = ctor.params;
            sym.Parameters[0].VariableName = "this";
            sym.Parameters[0].TypeName = typeName;
            // A scalar `const T&` binds the temporary the argument converts into: its sequence
            // ranks as that conversion ([over.ics.ref]), so the by-value referent stands in.
            for (size_t i = 1; i < sym.Parameters.size(); ++i)
            {
                const TypeAndValue& p = sym.Parameters[i];
                if (!p.Pointer || p.ElemPointer || p.IsCxxRefToPointer || !p.CxxConstRef()
                    || p.IsRvalueRef)
                    continue;
                TypeAndValue value = referent(p);
                if (!value.Pointer && (value.IsInteger() != -1 || value.IsFloatingPoint() != -1
                                       || value.TypeName == "bool"))
                    sym.Parameters[i] = std::move(value);
            }
            std::vector<NamedVariable> args(1);
            args[0].TypeAndValue.TypeName = typeName;
            args.insert(args.end(), argVars.begin(), argVars.end());
            std::vector<CxxConversionRank> ranks = RankCxxConversionSequences(args, sym);
            if (ranks.empty()) return {};
            ranks.erase(ranks.begin());   // the implicit object is common to every candidate
            if (ranks.size() != argVars.size()) return {};
            for (const CxxConversionRank& r : ranks)
                if (r.rank < 0 || r.rank > 2) return {};
            viable.push_back({ &ctor, std::move(ranks) });
        }
        const Ranked* best = nullptr;
        for (const Ranked& x : viable)
        {
            bool wins = true;
            for (const Ranked& y : viable)
            {
                bool crossing = false;
                if (&x != &y && CompareCxxConversionRanks(x.ranks, y.ranks, crossing) != -1)
                    wins = false;
            }
            if (wins) { best = &x; break; }
        }
        if (best == nullptr || best->ctor->isDeleted) return {};
        for (size_t i = 0; i < argVars.size(); ++i)
        {
            const TypeAndValue param = referent(best->ctor->params[i + 1]);
            if (floatToIntegerOnly)
            {
                const bool floatingSource = argVars[i].TypeAndValue.IsFloatingPoint() != -1
                    || (argVars[i].BaseType != nullptr && argVars[i].BaseType->isFloatingPointTy());
                if (!floatingSource || param.TypeName == "bool" || param.IsInteger() == -1)
                    continue;
            }
            // An integer null constant bound to a scalar reference is the zero of the referent: no narrowing.
            if (best->ctor->params[i + 1].Pointer && !param.Pointer && param.IsInteger() != -1
                && IsNullPointerConstantArgument(argVars[i], true))
                continue;
            const ScalarArgConversion conv = ClassifyScalarArgConversion(argVars[i], param);
            if (conv != ScalarArgConversion::Narrow && conv != ScalarArgConversion::EnumMismatch)
                continue;
            const std::string from = !best->ranks[i].from.empty() ? best->ranks[i].from
                : !argVars[i].TypeAndValue.TypeName.empty() ? argVars[i].TypeAndValue.TypeName
                    : argVars[i].LiteralIdentity.get();
            return std::format("constructor that C++ selects for these arguments narrows argument {} "
                               "from '{}' to '{}' (no implicit narrowing at a call); cast it explicitly",
                               i + 1, DisplayTypeNameForDiagnostic(from), param.TypeName);
        }
        return {};
}

bool LLVMBackend::HasHiddenScalarCxxConstructor(const std::string& typeName,
        const std::vector<TypeAndValue>& argTypes,
        const std::vector<NamedVariable>* argVars) const
{
        bool anyScalar = false;
        for (const TypeAndValue& tv : argTypes)
            anyScalar = anyScalar || (!tv.Pointer && (tv.IsInteger() != -1
                || tv.IsFloatingPoint() != -1 || tv.TypeName == "bool"
                || !GetEnumBackingType(tv.TypeName).empty()));
        if (!anyScalar && argVars != nullptr)
            anyScalar = std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                return CxxUnnamedEnumExpression(arg.Storage) != nullptr;
            });
        if (!anyScalar) return false;
        // A constructor template binds only a real scalar: `&p` (an address-of pointer value) reads
        // as an int here but is pointer-shaped, so it keeps the listed refusal.
        const bool sizedVars = argVars != nullptr && argVars->size() == argTypes.size();
        bool anyRealScalar = false;
        for (size_t i = 0; !anyRealScalar && i < argTypes.size(); ++i)
        {
            const TypeAndValue& tv = argTypes[i];
            if (tv.Pointer || tv.PointerDepth != 0 || (sizedVars && (*argVars)[i].IsCxxAddressOfPointerValue))
                continue;
            anyRealScalar = tv.IsInteger() != -1 || tv.IsFloatingPoint() != -1
                || tv.TypeName == "bool" || !GetEnumBackingType(tv.TypeName).empty()
                || (sizedVars && CxxUnnamedEnumExpression((*argVars)[i].Storage) != nullptr);
        }
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        // A tie needs a visible constructor to tie with: a class whose only fitting constructor is
        // deleted keeps CFlat's own "no constructor" refusal.
        auto fitsArity = [&](const cflat_cinterop::RawCxxMember& member) {
            return member.kind == cflat_cinterop::RawCxxMember::Constructor
                && member.name == "__ctor" && !member.isCopyCtor && !member.isMoveCtor
                && member.paramTypes.size() >= argTypes.size() + 1;
        };
        bool hidden = false;
        bool visible = false;
        for (const auto& member : Pin(record->second.members))
        {
            if (!fitsArity(member)) continue;
            // Protected is hidden too: a CFlat call site is never inside a derived class.
            if (member.isDeleted || member.access != cflat_cinterop::AccessPublic) hidden = true;
            else visible = true;
        }
        for (const auto& ctorTemplate : record->second.ctorTemplates)
        {
            if (!anyRealScalar) break;
            if (ctorTemplate.paramTypes.size() < argTypes.size()) continue;
            bool fits = true;
            size_t fixedCount = ctorTemplate.paramTypes.size();
            if (ctorTemplate.hasParameterPack && fixedCount != 0) --fixedCount;
            if (argTypes.size() > fixedCount
                && !ctorTemplate.hasParameterPack && !ctorTemplate.variadic)
                fits = false;
            for (size_t i = argTypes.size(); fits && i < fixedCount; ++i)
                fits = i < ctorTemplate.defaulted.size() && ctorTemplate.defaulted[i] != 0;
            if (!fits) continue;
            if (ctorTemplate.isDeleted
                || ctorTemplate.access != static_cast<int>(cflat_cinterop::AccessPublic))
                hidden = true;
            else
                visible = true;
        }
        return hidden && visible;
}

bool LLVMBackend::HasDefaultedCxxConstructorTie(const std::string& typeName,
        const std::vector<TypeAndValue>& argTypes, bool allowExplicit) const
{
        const CxxClassInfo* listed = GetCxxClassInfoWithConstructors(typeName);
        if (listed == nullptr) return false;
        std::vector<const CxxClassInfo::Structor*> candidates;
        for (const auto& ctor : listed->constructors)
        {
            if (ctor.isCopyCtor || ctor.isMoveCtor || (!allowExplicit && ctor.isExplicit)
                || ctor.params.size() < argTypes.size() + 1)
                continue;
            bool viable = true;
            for (size_t i = argTypes.size() + 1; viable && i < ctor.params.size(); ++i)
                viable = i < ctor.defaultArgs.size() && !ctor.defaultArgs[i].kind.empty();
            if (viable) candidates.push_back(&ctor);
        }
        auto sameParameter = [](const TypeAndValue& a, const TypeAndValue& b) {
            return a.TypeName == b.TypeName && a.Pointer == b.Pointer
                && a.ElemPointer == b.ElemPointer && a.PointerDepth == b.PointerDepth
                && a.IsAlias == b.IsAlias && a.IsRvalueRef == b.IsRvalueRef
                && a.IsCxxRefToPointer == b.IsCxxRefToPointer
                && a.IsFunctionPointer == b.IsFunctionPointer
                && a.ConstMask == b.ConstMask;
        };
        for (size_t i = 0; i < candidates.size(); ++i)
            for (size_t j = i + 1; j < candidates.size(); ++j)
            {
                const auto& a = *candidates[i];
                const auto& b = *candidates[j];
                if (a.params.size() == b.params.size()) continue;
                bool sameSuppliedTypes = true;
                for (size_t p = 1; sameSuppliedTypes && p <= argTypes.size(); ++p)
                    sameSuppliedTypes = sameParameter(a.params[p], b.params[p]);
                if (sameSuppliedTypes) return true;
            }
        return false;
}

bool LLVMBackend::CxxConstructorNeedsClangResolution(
        const std::string& typeName, const CxxClassInfo::Structor* selected,
        const std::vector<TypeAndValue>& argTypes,
        const std::vector<NamedVariable>* argVars, bool allowExplicit,
        bool* nullPointerCandidate, bool rankScalarReferenceSet) const
{
        if (nullPointerCandidate != nullptr) *nullPointerCandidate = false;
        // An unnamed enum constant reaches here as int: only clang ranks the enum constructor template.
        if (argVars != nullptr
            && std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                return CxxUnnamedEnumTemplateArgument(typeName, arg);
            }))
            return true;
        // An unnamed-enum rvalue: the listed constructors rank it as int, clang ranks the enum one.
        if (argVars != nullptr
            && std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                return IsUnnamedEnumValue(arg);
            }))
            return true;
        if (argVars != nullptr
            && std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                return !CxxUnnamedEnumAliasForArgument(arg).empty();
            }))
            return true;
        // LVPAR2: a scoped enum never converts to an integer, and the listed set ranks
        // E / E& / E&& ties itself. Clang decides, so an ambiguous or refused pick is refused.
        if (argVars != nullptr
            && std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                return !arg.TypeAndValue.Pointer && (arg.TypeAndValue.IsScopedEnum
                    || IsScopedEnumTypeName(arg.TypeAndValue.TypeName));
            }))
            return true;
        if (HasDefaultedCxxConstructorTie(typeName, argTypes, allowExplicit)) return true;
        // `nullptr` binds a `X *const &` constructor through a temporary, which the listed set does
        // not admit: beside the listed pick, only clang ranks the two (a by-value `X *` ties).
        if (selected != nullptr && argVars != nullptr)
            if (auto raw = cxxRecordEntries_.find(typeName); raw != cxxRecordEntries_.end())
                for (size_t i = 0; i < argVars->size(); ++i)
                {
                    if (!IsCxxNullTypedArgument((*argVars)[i])) continue;
                    for (const auto& member : Pin(raw->second.members))
                        if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                            && !member.isDeleted && member.paramTypes.size() == argVars->size() + 1
                            && IsCxxConstRefToPointerSpelling(member.paramTypes[i + 1]))
                            return true;
                }
        const bool addressValue = argVars != nullptr
            && std::any_of(argVars->begin(), argVars->end(), [](const NamedVariable& arg) {
                return arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr;
            });
        if (!rankScalarReferenceSet && !addressValue
            && CxxCtorForwardsScalarReference(typeName, argTypes)) return true;
        if (argVars != nullptr && argVars->size() == argTypes.size())
            if (const CxxClassInfo* listed = GetCxxClassInfoWithConstructors(typeName);
                listed != nullptr)
            {
                if (addressValue)
                {
                    auto raw = cxxRecordEntries_.find(typeName);
                    if (raw != cxxRecordEntries_.end()
                        && !raw->second.ctorTemplates.empty())
                    {
                        for (const cflat_cinterop::RawCxxCtorTemplate& ctorTemplate
                             : raw->second.ctorTemplates)
                        {
                            const size_t arity = argVars->size();
                            size_t packIndex = ctorTemplate.paramTypes.size();
                            if (ctorTemplate.hasParameterPack)
                                for (size_t i = 0; i < ctorTemplate.paramTypes.size(); ++i)
                                    if (ctorTemplate.paramTypes[i].ends_with("..."))
                                    { packIndex = i; break; }
                            const bool trailingPack = ctorTemplate.hasParameterPack
                                && packIndex + 1 == ctorTemplate.paramTypes.size();
                            const size_t fixedCount = ctorTemplate.hasParameterPack
                                && packIndex < ctorTemplate.paramTypes.size()
                                ? ctorTemplate.paramTypes.size() - 1
                                : ctorTemplate.paramTypes.size();
                            size_t required = fixedCount;
                            for (size_t i = 0; i < fixedCount; ++i)
                                if (i < ctorTemplate.defaulted.size() && ctorTemplate.defaulted[i])
                                { required = i; break; }
                            bool viable = arity >= required
                                && (trailingPack || ctorTemplate.variadic || arity <= fixedCount);
                            for (size_t i = arity; viable
                                 && i < fixedCount; ++i)
                                viable = i < ctorTemplate.defaulted.size()
                                    && ctorTemplate.defaulted[i] != 0;
                            bool acceptsAddressValue = true;
                            for (size_t i = 0; i < argVars->size(); ++i)
                            {
                                if (!(*argVars)[i].IsCxxAddressOfPointerValue
                                    || (*argVars)[i].Storage != nullptr)
                                    continue;
                                if (i >= ctorTemplate.paramTypes.size())
                                {
                                    if (!ctorTemplate.variadic && !ctorTemplate.hasParameterPack)
                                        acceptsAddressValue = false;
                                    continue;
                                }
                                const size_t parameterIndex = trailingPack && i >= packIndex
                                    ? packIndex : i;
                                const std::string& param = ctorTemplate.paramTypes[parameterIndex];
                                const size_t ref = param.find('&');
                                size_t afterRef = ref == std::string::npos ? ref : ref + 1;
                                while (afterRef != std::string::npos && afterRef < param.size()
                                       && std::isspace(static_cast<unsigned char>(param[afterRef])))
                                    ++afterRef;
                                if (ref != std::string::npos
                                    && (afterRef == param.size() || param[afterRef] != '&')
                                    && param.find("const") == std::string::npos)
                                    acceptsAddressValue = false;
                            }
                            if (viable && acceptsAddressValue) return true;
                        }
                    }
                    else if (listed->hasCtorTemplate)
                    {
                        // The template's arity is unavailable, so keep clang as the oracle.
                        return true;
                    }
                    auto* self = const_cast<LLVMBackend*>(this);
                    for (const CxxClassInfo::Structor& ctor : listed->constructors)
                    {
                        if (ctor.params.empty() || argVars->size() > ctor.params.size() - 1)
                            continue;
                        bool defaults = true;
                        for (size_t i = argVars->size(); defaults && i < ctor.params.size() - 1; ++i)
                            defaults = i + 1 < ctor.defaultArgs.size()
                                && !ctor.defaultArgs[i + 1].kind.empty();
                        if (!defaults) continue;
                        FunctionSymbol candidate;
                        candidate.IsCxx = true;
                        candidate.IsMethod = true;
                        candidate.UniqueName = ctor.linkageName;
                        candidate.Parameters = ctor.params;
                        candidate.Parameters[0].VariableName = "this";
                        candidate.Parameters[0].TypeName = typeName;
                        std::vector<NamedVariable> arguments(1);
                        arguments[0].TypeAndValue.TypeName = typeName;
                        arguments.insert(arguments.end(), argVars->begin(), argVars->end());
                        auto ranks = self->RankCxxConversionSequences(arguments, candidate);
                        if (ranks.size() != arguments.size()) continue;
                        bool viable = true;
                        bool readsAddressValue = false;
                        for (size_t i = 0; i < argVars->size(); ++i)
                        {
                            // Every argument must be viable, not only the address-of ones (Multi(&p, 7)).
                            viable = viable && ranks[i + 1].cxxViable;
                            if (!(*argVars)[i].IsCxxAddressOfPointerValue
                                || (*argVars)[i].Storage != nullptr)
                                continue;
                            const TypeAndValue& param = ctor.params[i + 1];
                            readsAddressValue = readsAddressValue
                                || !param.IsCxxRefToPointer || param.CxxConstRef()
                                || param.IsRvalueRef;
                        }
                        if (viable && readsAddressValue) return true;
                    }
                }
            }
        if (addressValue) return false;
        if (selected != nullptr && !selected->isCopyCtor && !selected->isMoveCtor
            && selected->params.size() >= argTypes.size() + 1)
            for (size_t i = 0; i < argTypes.size(); ++i)
            {
                const TypeAndValue& param = selected->params[i + 1];
                // Only a reference TO A POINTER needs the slot forwarded through clang; a record
                // or scalar reference keeps the direct ABI ctor (T131 r3).
                if (param.IsCxxRefToPointer && !param.IsFunctionPointer)
                    return true;
            }
        // A deleted/private/protected ctor is dropped at harvest yet still ranks in a C++ tie, so
        // such a call goes to clang, which decides the tie and the access/deleted refusal.
        if (selected != nullptr && HasHiddenScalarCxxConstructor(typeName, argTypes, argVars))
        {
            // Clang-only set, like a null-pointer tie: its refusal must reach the caller.
            if (nullPointerCandidate != nullptr) *nullPointerCandidate = true;
            return true;
        }
        // CFlat drops a narrowing sibling C++ still ranks (SCL(char) beside SCL(long), int 5).
        // Only a widening pick can tie with it, so only that pick is checked here.
        if (selected != nullptr && argVars != nullptr && argVars->size() == argTypes.size()
            && selected->params.size() >= argTypes.size() + 1)
        {
            // An unsuffixed literal lowers at its smallest width; its C++ type is LiteralIdentity.
            std::vector<NamedVariable> cxxArgs = *argVars;
            for (NamedVariable& arg : cxxArgs)
                if (arg.TypeAndValue.TypeName.empty() && !arg.LiteralIdentity.empty())
                    arg.TypeAndValue.TypeName = arg.LiteralIdentity;
            // Exact by width is still a conversion when C++ `long` (or `ulong`) meets another
            // integer type: LLP64 Windows makes long 32 bits, LP64 macOS makes long long 64 bits.
            // Likewise short/unsigned short, int/unsigned int and an unscoped enum beside an
            // integer: a C++ conversion of equal rank, which the narrowing sibling ties with.
            auto sameWidthIdentityDiffers = [&](const NamedVariable& arg, size_t index) {
                const TypeAndValue& want = selected->params[index];
                if (!arg.TypeAndValue.IsScopedEnum && !ResolveEnumTypeName(arg.TypeAndValue.TypeName).empty())
                    return ResolveEnumTypeName(want.TypeName).empty();
                FunctionSymbol symbol;
                symbol.IsCxx = true;
                symbol.IsMethod = true;
                symbol.UniqueName = selected->linkageName;
                symbol.Parameters = selected->params;
                // A literal's lowered width is not its C++ type (`5` is int even when it lowers as i8).
        const std::string have = !arg.LiteralIdentity.empty() ? arg.LiteralIdentity.get()
                                                                       : IntegerArgumentIdentity(arg, true);
                const std::string wanted = ResolveTypeAlias(CxxIntegerParameterIdentity(symbol, index, want));
                return !have.empty() && !wanted.empty()
                    && CanonicalPrimitiveTypeName(have) != CanonicalPrimitiveTypeName(wanted);
            };
            bool selectedWidens = false;
            for (size_t i = 0; i < cxxArgs.size(); ++i)
            {
                const TypeAndValue& want = selected->params[i + 1];
                const std::string& have = cxxArgs[i].TypeAndValue.TypeName;
                const ScalarArgConversion conv = ClassifyScalarArgConversion(cxxArgs[i], want, false);
                const bool longMeetsOther = !have.empty() && have != want.TypeName
                    && (have == "long" || have == "ulong" || want.TypeName == "long"
                        || want.TypeName == "ulong");
                selectedWidens |= conv == ScalarArgConversion::Widen
                    || (conv == ScalarArgConversion::Exact
                        && (longMeetsOther || sameWidthIdentityDiffers(cxxArgs[i], i + 1)));
            }
            const CxxClassInfo* listed = selectedWidens ? GetCxxClassInfoWithConstructors(typeName)
                                                        : nullptr;
            if (listed != nullptr)
                for (const CxxClassInfo::Structor& candidate : listed->constructors)
                {
                    if (candidate.params.empty() || candidate.linkageName == selected->linkageName
                        || (!allowExplicit && candidate.isExplicit)
                        || cxxArgs.size() > candidate.params.size() - 1)
                        continue;
                    for (size_t i = 0; i < cxxArgs.size(); ++i)
                        if (ClassifyScalarArgConversion(cxxArgs[i], candidate.params[i + 1], false)
                            == ScalarArgConversion::Narrow)
                        {
                            // Clang-only set: the listed pick is not C++'s; surface its refusal.
                            if (nullPointerCandidate != nullptr) *nullPointerCandidate = true;
                            return true;
                        }
                }
        }
        if (selected != nullptr && argVars != nullptr && argVars->size() == argTypes.size()
            && std::any_of(argVars->begin(), argVars->end(), [&](const NamedVariable& arg) {
                   return IsNullPointerConstantArgument(arg, true);
               }))
        {
            const CxxClassInfo* listed = GetCxxClassInfoWithConstructors(typeName);
            if (listed != nullptr)
            {
                auto* self = const_cast<LLVMBackend*>(this);
                auto rankCandidate = [&](const CxxClassInfo::Structor& candidate) {
                    FunctionSymbol symbol;
                    symbol.IsCxx = true;
                    symbol.IsMethod = true;
                    symbol.UniqueName = candidate.linkageName;
                    symbol.Parameters = candidate.params;
                    symbol.Parameters[0].VariableName = "this";
                    symbol.Parameters[0].TypeName = typeName;
                    std::vector<NamedVariable> args(1);
                    args[0].TypeAndValue.TypeName = typeName;
                    args.insert(args.end(), argVars->begin(), argVars->end());
                    std::vector<CxxConversionRank> ranks = self->RankCxxConversionSequences(args, symbol);
                    if (ranks.size() != args.size()) return std::vector<CxxConversionRank>{};
                    ranks.erase(ranks.begin());
                    for (size_t i = 0; i < argVars->size(); ++i)
                    {
                        const TypeAndValue& param = candidate.params[i + 1];
                        if (!IsNullPointerConstantArgument((*argVars)[i], true)
                            || param.Pointer || param.IsAlias || param.IsRvalueRef)
                            continue;
                        const std::string target = self->CxxIntegerParameterIdentity(symbol, i + 1, param);
                        TypeAndValue integralTarget;
                        integralTarget.TypeName = target;
                        if (target.empty() || (target != "bool" && integralTarget.IsInteger() == -1))
                            continue;
                        // This is C++ viability for null-pointer overload ties; it does not relax
                        // CFlat's separate no-implicit-narrowing rule for ordinary call arguments.
                        if (!ranks[i].cxxViable)
                        {
                            ranks[i].rank = 2;
                            ranks[i].cxxViable = true;
                        }
                    }
                    return ranks;
                };
                std::vector<CxxConversionRank> selectedRanks = rankCandidate(*selected);
                const bool selectedCxxViable = selectedRanks.size() == argVars->size()
                    && std::all_of(selectedRanks.begin(), selectedRanks.end(),
                        [](const CxxConversionRank& rank) { return rank.cxxViable; });
                bool selectedHasNullPointerParam = false;
                for (size_t i = 0; i < argVars->size(); ++i)
                    selectedHasNullPointerParam |= IsNullPointerConstantArgument((*argVars)[i], true)
                        && (selected->params[i + 1].Pointer || selected->params[i + 1].IsFunctionPointer);
                for (const CxxClassInfo::Structor& candidate : listed->constructors)
                {
                    if (!allowExplicit && candidate.isExplicit) continue;
                    if (candidate.params.empty()) continue;
                    const size_t parameterCount = candidate.params.size() - 1;
                    if (argVars->size() > parameterCount) continue;
                    bool defaults = true;
                    for (size_t i = argVars->size(); defaults && i < parameterCount; ++i)
                        defaults = i + 1 < candidate.defaultArgs.size()
                            && !candidate.defaultArgs[i + 1].kind.empty();
                    if (!defaults) continue;
                    bool hasNullPointerParam = false;
                    for (size_t i = 0; i < argVars->size(); ++i)
                        hasNullPointerParam |= IsNullPointerConstantArgument((*argVars)[i], true)
                            && (candidate.params[i + 1].Pointer || candidate.params[i + 1].IsFunctionPointer);
                    if (!hasNullPointerParam && !selectedHasNullPointerParam) continue;
                    if (candidate.linkageName == selected->linkageName) continue;
                    std::vector<CxxConversionRank> ranks = rankCandidate(candidate);
                    if (ranks.size() != argVars->size()
                        || !std::all_of(ranks.begin(), ranks.end(),
                            [](const CxxConversionRank& rank) { return rank.cxxViable; }))
                        continue;
                    if (hasNullPointerParam && !selectedCxxViable)
                    {
                        if (nullPointerCandidate != nullptr) *nullPointerCandidate = true;
                        return true;
                    }
                    if (!selectedCxxViable) continue;
                    bool crossing = false;
                    if (CompareCxxConversionRanks(ranks, selectedRanks, crossing) != 1)
                    {
                        if (nullPointerCandidate != nullptr) *nullPointerCandidate = true;
                        return true;
                    }
                }
            }
        }
        // The normal constructor projection omits C ellipsis constructors. If this call supplies
        // arguments beyond a public variadic constructor's fixed parameters, let clang rank it.
        if (auto raw = cxxRecordEntries_.find(typeName); raw != cxxRecordEntries_.end())
            for (const auto& member : Pin(raw->second.members))
                if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && member.variadic && !member.isDeleted
                    && member.access == cflat_cinterop::AccessPublic)
                {
                    const size_t fixedCount = member.paramTypes.empty()
                        ? 0 : member.paramTypes.size() - 1;
                    if (argTypes.size() > fixedCount) return true;
                }
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || !info->hasCtorTemplate) return false;
        if (selected == nullptr) return true;
        // A copy / move ctor picked for a DERIVED source can lose to an exact template (`T(const U&)`).
        const bool derivedSource = argTypes.size() == 1 && !argTypes[0].Pointer
            && IsCxxRecord(argTypes[0].TypeName)
            && ResolveTypeAlias(argTypes[0].TypeName) != ResolveTypeAlias(typeName)
            && IsCxxBaseOf(typeName, argTypes[0].TypeName);
        if ((selected->isCopyCtor || selected->isMoveCtor) && !derivedSource) return false;
        if (selected->params.size() < argTypes.size() + 1) return true;
        for (size_t i = 0; i < argTypes.size(); ++i)
        {
            const TypeAndValue& want = selected->params[i + 1];
            const TypeAndValue& got = argTypes[i];
            if (want.TypeName != got.TypeName) return true;
            if (want.Pointer == got.Pointer && want.ElemPointer == got.ElemPointer) continue;
            // A reference parameter is an indirect pointer here; binding it to a value of
            // exactly its referent type is still an identity conversion.
            const bool reference = want.IsAlias || want.IsRvalueRef || want.CxxConstRef();
            if (reference && want.Pointer && !want.ElemPointer && !got.Pointer) continue;
            return true;
        }
        return false;
}

bool LLVMBackend::CxxCtorSetRequiresFloatToInteger(
        const std::string& typeName, const std::vector<TypeAndValue>& argTypes) const
{
        if (argTypes.size() != 1 || argTypes.front().IsFloatingPoint() == -1) return false;

        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        if (info == nullptr || info->hasCtorTemplate) return false;
        bool sawCandidate = false;
        for (const CxxClassInfo::Structor& ctor : info->constructors)
        {
            if (ctor.isDeleted || ctor.params.empty()) continue;
            if (ctor.isCopyCtor || ctor.isMoveCtor) continue;
            const size_t paramCount = ctor.params.size() - 1;
            if (argTypes.size() > paramCount) continue;
            bool defaultsAvailable = true;
            for (size_t i = argTypes.size(); i < paramCount; ++i)
                if (i + 1 >= ctor.defaultArgs.size() || ctor.defaultArgs[i + 1].kind.empty())
                    defaultsAvailable = false;
            if (!defaultsAvailable) continue;

            const TypeAndValue& param = ctor.params[1];
            const bool reference = param.Pointer && !param.ElemPointer
                && (param.IsAlias || param.IsRvalueRef || param.CxxConstRef());
            // A floating argument never reaches a pointer parameter, nor a non-const lvalue
            // reference; `const T&` and `T&&` bind a converted temporary like `T`.
            if (param.Pointer && !reference) continue;
            if (reference && !param.CxxConstRef() && !param.IsRvalueRef) continue;
            TypeAndValue arithmetic = param;
            arithmetic.DropCxxRef();
            arithmetic.Pointer = false;
            arithmetic.IsAlias = arithmetic.IsRvalueRef = false;
            if (arithmetic.IsInteger() == -1 && arithmetic.IsFloatingPoint() == -1) continue;
            if (arithmetic.IsFloatingPoint() != -1) return false;
            sawCandidate = true;
        }
        return sawCandidate;
}

void LLVMBackend::ConvertCxxCtorThunkArguments(const std::string& wrapperName,
                                               std::vector<NamedVariable>& arguments)
{
        auto it = functionTable.find(wrapperName);
        if (it == functionTable.end() || it->second.size() != 1) return;
        const std::vector<TypeAndValue>& params = it->second.front().Parameters;
        for (size_t i = 1; i < arguments.size() && i < params.size(); ++i)
        {
            NamedVariable& arg = arguments[i];
            const TypeAndValue& param = params[i];
            // FWDTPL: a moved scalar or non-owning pointer retires no name (as the paren form, RVMOVE r3).
            if (IsCxxMovedScalarBraceObject(arg) || IsCxxMovedConstScalarObject(arg)
                || IsCxxMovedBorrowedPointerObject(arg))
                arg.CallerName.clear();
            if (arg.TypeAndValue.Pointer || arg.Primary == nullptr) continue;
            llvm::Type* have = arg.Primary->getType();
            if (!have->isIntegerTy() && !have->isFloatingPointTy()) continue;
            // A reference parameter is a pointer to the scalar; a by-value one is the scalar.
            const bool reference = param.Pointer && !param.ElemPointer
                && (param.IsAlias || param.IsRvalueRef || param.CxxConstRef());
            if (param.Pointer && !reference) continue;
            TypeAndValue scalar = param;
            scalar.DropCxxRef();
            scalar.Pointer = false;
            scalar.IsAlias = scalar.IsRvalueRef = false;
            llvm::Type* want = GetType(scalar);
            if (want == nullptr || want == have
                || (!want->isIntegerTy() && !want->isFloatingPointTy())) continue;
            // bool converts as 0/1, and a floating source into an unsigned integer is fptoui.
            if (have->isFloatingPointTy() && want->isIntegerTy() && !want->isIntegerTy(1)
                && scalar.IsUnsignedInteger() != -1)
                arg.Primary = FreezeFloatToInt(builder->CreateFPToUI(arg.Primary, want), arg.Primary);
            else
                arg.Primary = CreateCast(arg.Primary, want, !have->isIntegerTy(1)
                    && arg.TypeAndValue.IsUnsignedInteger() == -1);
            arg.Storage = nullptr;
            arg.CallerName.clear();
            arg.LiteralIdentity.clear();
            arg.TypeAndValue.TypeName = scalar.TypeName;
            arg.TypeAndValue.Pointer = false;
        }
}

/*
 * T416: may any constructor of this arity bind argument `position` by reference? A reference binding
 * reads the caller's slot at the thunk call, after later arguments ran; a by-value position is copied
 * when its argument is evaluated.
 */
static bool CtorMayBindScalarByReference(const std::vector<cflat_cinterop::RawCxxMember>& members,
                                         const std::vector<cflat_cinterop::RawCxxCtorTemplate>& templates,
                                         size_t position, size_t argCount, bool constAccepting = false)
{
        // constAccepting: instead, does a viable candidate take this position as anything but a mutable `T&`?
        const auto matches = [constAccepting](const std::string& spelling) {
            if (!constAccepting) return spelling.ends_with("&");
            return !(spelling.ends_with("&") && !spelling.ends_with("&&") && !spelling.starts_with("const "));
        };
        // Arity viability: a candidate takes this call's argument count when it declares enough
        // parameters without defaults, and either no more than it declares or a trailing `...`.
        // `defaulted` is the parameter list's default flags; `first` is the parameters before it.
        const auto viable = [argCount](size_t paramCount, const auto& defaulted,
                                       bool variadic, bool hasParameterPack) {
            const size_t fixedCount = hasParameterPack && paramCount > 0
                ? paramCount - 1 : paramCount;
            size_t required = fixedCount;
            for (size_t i = 0; i < fixedCount; ++i)
                if (i < defaulted.size() && defaulted[i]) { required = i; break; }
            return argCount >= required
                && (hasParameterPack || variadic || argCount <= fixedCount);
        };
        // A template's parameter list has no `this` entry; a binding by reference keeps the slot.
        // A parameter pack ("A &...") absorbs any count, so positions at or past it take its spelling.
        for (const auto& ctorTemplate : templates)
        {
            const auto& params = ctorTemplate.paramTypes;
            size_t pack = params.size();
            for (size_t i = 0; i < params.size(); ++i)
                if (params[i].ends_with("...")) { pack = i; break; }
            if (!ctorTemplate.hasParameterPack || pack == params.size())
            {
                if (position < params.size() && viable(params.size(), ctorTemplate.defaulted,
                        ctorTemplate.variadic, false)
                    && matches(params[position])) return true;
                continue;
            }
            /*
             * A non-final pack is a non-deduced context ([temp.deduct.call]/1) and a constructor takes no
             * explicit template arguments, so the pack is empty: argument i binds the i-th parameter after it.
             */
            if (pack + 1 < params.size())
            {
                const std::vector<std::string> after(params.begin() + pack + 1, params.end());
                std::vector<bool> afterDefaults;
                for (size_t i = pack + 1; i < params.size(); ++i)
                    afterDefaults.push_back(i < ctorTemplate.defaulted.size() && ctorTemplate.defaulted[i]);
                if (position < after.size()
                    && viable(after.size(), afterDefaults, ctorTemplate.variadic, false)
                    && matches(after[position])) return true;
                continue;
            }
            if (!viable(params.size(), ctorTemplate.defaulted, ctorTemplate.variadic,
                        ctorTemplate.hasParameterPack)) continue;
            std::string spelling = params[position < pack ? position : pack];
            if (spelling.ends_with("...")) spelling.resize(spelling.size() - 3);
            while (!spelling.empty() && spelling.back() == ' ') spelling.pop_back();
            if (matches(spelling)) return true;
        }
        for (const auto& member : members)
        {
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                || position + 1 >= member.paramTypes.size()) continue;
            // Entry 0 of a member's parameter list is `this`; its defaults align with the same list.
            std::vector<bool> defaulted;
            for (size_t i = 1; i < member.paramTypes.size(); ++i)
                defaulted.push_back(i < member.defaultArgs.size() && !member.defaultArgs[i].kind.empty());
            if (!viable(member.paramTypes.size() - 1, defaulted, member.variadic, false)) continue;
            const std::string& parameter = member.paramTypes[position + 1];
            if (parameter.ends_with("...")) continue;
            if (matches(parameter)) return true;
        }
        return false;
}

bool LLVMBackend::RequestCxxVariadicConstructor(
        const std::string& typeName, const std::vector<NamedVariable>& arguments,
        std::string& wrapperName, std::string& error, bool copyInit,
        bool* noViableCandidate)
{
        if (noViableCandidate != nullptr) *noViableCandidate = false;
        error.clear();
        wrapperName.clear();
        lastCxxVariadicCtorClangRefused_ = false;

        // An implicit conversion can recurse through overload ranking back into the same ctor
        // request. Direct-init and copy-init share this key: only one may resolve at a time.
        std::string shapeKey;
        auto appendKeyString = [&](std::string_view value) {
            shapeKey += std::to_string(value.size());
            shapeKey += ':';
            shapeKey.append(value);
            shapeKey += ';';
        };
        auto appendKeyInt = [&](int value) {
            shapeKey += std::to_string(value);
            shapeKey += ';';
        };
        appendKeyString(typeName);
        appendKeyInt(static_cast<int>(arguments.size()));
        for (const NamedVariable& arg : arguments)
        {
            const TypeAndValue& type = arg.TypeAndValue;
            appendKeyString(type.TypeName);
        appendKeyString(arg.InferSourceTypeName.get());
        appendKeyString(arg.LiteralIdentity.get());
        appendKeyString(arg.CxxArithIdentity.get());
            appendKeyInt(type.Pointer);
            appendKeyInt(type.ElemPointer);
            appendKeyInt(type.PointerDepth);
            appendKeyInt(type.IsAlias);
            appendKeyInt(type.IsRvalueRef);
            appendKeyInt(type.IsCxxRefToPointer);
            appendKeyInt(type.ConstMask);
            appendKeyInt(type.CxxRefLevel);
            appendKeyInt(type.IsFunctionPointer);
            appendKeyInt(type.IsArrayView);
            appendKeyInt(type.IsInterface);
            appendKeyInt(arg.IsCxxAddressOfPointerValue);
            appendKeyInt(arg.IsTopLevelConst);
            appendKeyInt(arg.IsRvalue);
            appendKeyInt(arg.CxxLvalueKind);
            appendKeyInt(arg.Storage != nullptr);
            appendKeyInt(arg.BaseType == nullptr ? -1 : static_cast<int>(arg.BaseType->getTypeID()));
            appendKeyInt(arg.BaseType != nullptr && arg.BaseType->isIntegerTy()
                ? static_cast<int>(arg.BaseType->getIntegerBitWidth()) : 0);
            if (const auto* structure = llvm::dyn_cast_or_null<llvm::StructType>(arg.BaseType))
                appendKeyString(structure->getName().str());
            else
                appendKeyString({});
        }
        if (!cxxVariadicCtorRequestsInProgress_.insert(shapeKey).second)
        {
            // Re-entry cycle: report no cause so the outer request does not quote a stale one.
            lastCxxWrapperCause_.clear();
            lastCxxWrapperCauseKeys_.clear();
            lastCxxWrapperNoViableAtRequest_ = false;
            return false;
        }
        struct RequestGuard
        {
            std::unordered_set<std::string>& requests;
            std::string key;
            ~RequestGuard() { requests.erase(key); }
        } requestGuard{ cxxVariadicCtorRequestsInProgress_, std::move(shapeKey) };

        // A using-declaration can inherit a constructor template without putting a concrete
        // constructor in the derived record's member list. Look through public bases for the
        // variadic constructor that can accept the concrete call we are about to wrap.
        std::function<bool(const std::string&, std::set<std::string>&)> hasVariadicCtor;
        hasVariadicCtor = [&](const std::string& name, std::set<std::string>& seen) {
            if (!seen.insert(name).second) return false;
            auto record = cxxRecordEntries_.find(name);
            if (record == cxxRecordEntries_.end())
            {
                const size_t specialization = name.find('$');
                if (specialization != std::string::npos)
                    record = cxxRecordEntries_.find(name.substr(0, specialization));
            }
            if (record != cxxRecordEntries_.end())
                for (const auto& member : Pin(record->second.members))
                    if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                        && (member.variadic || member.requiresConstructorWrapper)
                        && member.access == cflat_cinterop::AccessPublic)
                        return true;
            auto info = cxxClasses_.find(name);
            if (info == cxxClasses_.end()) return false;
            for (const auto& base : info->second.bases)
                if (base.access == cflat_cinterop::AccessPublic
                    && hasVariadicCtor(base.name, seen))
                    return true;
            return false;
        };
        std::set<std::string> seen;
        // No variadic/inherited constructor in the record still leaves the TEMPLATE constructors
        // clang never lists (std::optional's converting ctor). Try the wrapper anyway, but report
        // nothing when it fails so the caller keeps its own overload diagnostic.
        const bool unnamedEnumArgument = std::any_of(
            arguments.begin(), arguments.end(), [&](const NamedVariable& arg) {
                return !CxxUnnamedEnumArgumentTypeSpelling(arg).empty();
            });
        // LVPAR2: a scoped enum argument has no listed int fallback; clang's refusal stands.
        const bool scopedEnumArgument = std::any_of(
            arguments.begin(), arguments.end(), [&](const NamedVariable& arg) {
                return !arg.TypeAndValue.Pointer && (arg.TypeAndValue.IsScopedEnum
                    || IsScopedEnumTypeName(arg.TypeAndValue.TypeName));
            });
        bool declaredWrapperCtor = hasVariadicCtor(typeName, seen)
            || unnamedEnumArgument;
        // A hidden deleted or private sibling tie is decided by clang: its refusal must surface.
        if (!declaredWrapperCtor)
        {
            std::vector<TypeAndValue> argTypes;
            for (const NamedVariable& arg : arguments)
            {
                TypeAndValue tv = CxxFixedArrayDecayType(arg);
                if (tv.TypeName.empty() && !arg.LiteralIdentity.empty())
                    tv.TypeName = arg.LiteralIdentity;
                argTypes.push_back(tv);
            }
            declaredWrapperCtor = HasHiddenScalarCxxConstructor(typeName, argTypes, &arguments)
                || HasDefaultedCxxConstructorTie(typeName, argTypes, !copyInit);
        }
        if (!declaredWrapperCtor && copyInit && arguments.size() == 1
            && !arguments.front().TypeAndValue.Pointer
            && IsCxxRecord(arguments.front().TypeAndValue.TypeName)
            && HasImplicitClassConversionOperator(arguments.front().TypeAndValue.TypeName))
            declaredWrapperCtor = true;
        if (!declaredWrapperCtor && copyInit && arguments.size() == 1
            && !arguments.front().TypeAndValue.Pointer
            && IsCxxRecord(arguments.front().TypeAndValue.TypeName)
            && ResolveTypeAlias(arguments.front().TypeAndValue.TypeName)
                == ResolveTypeAlias(typeName))
            declaredWrapperCtor = true;
        if (!declaredWrapperCtor && copyInit && arguments.size() == 1
            && CxxCopyInitNeedsClangWrapper(arguments.front(), typeName))
            declaredWrapperCtor = true;
        // A deleted converting constructor is clang's refusal for this source: report it.
        if (!declaredWrapperCtor && copyInit && arguments.size() == 1
            && !arguments.front().TypeAndValue.Pointer
            && IsCxxRecord(arguments.front().TypeAndValue.TypeName)
            && HasDeletedConvertingCtor(typeName))
            declaredWrapperCtor = true;
        if (!declaredWrapperCtor && IsForeignCxxClassWithConstructors(typeName))
            declaredWrapperCtor = std::any_of(arguments.begin(), arguments.end(),
                [](const NamedVariable& arg) { return IsCxxFixedArrayArgument(arg); });
        bool forwardsScalarReference = false;
        // Mark only this generated top-level declarator; nested tuple types may contain (&).
        static constexpr std::string_view kArrayReferenceParameterMarker =
            "(&cflat_array_argument_marker)";
        auto giveUp = [&](const char* why) {
            lastCxxVariadicCtorClangRefused_ = false;
            if (declaredWrapperCtor) error = why;
            return false;
        };

        std::string ownerSpelling;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            return giveUp("the C++ class type is not registered");
        }

        auto cflatTypeOf = [&](const NamedVariable& arg) {
            if (IsCxxNullTypedArgument(arg)) return std::string("std.nullptr_t");
            std::string type = CxxUnnamedEnumAliasForArgument(arg);
            if (type.empty())
                type = !arg.LiteralIdentity.empty()
                ? arg.LiteralIdentity.get() : arg.TypeAndValue.TypeName;
            bool pointer = arg.TypeAndValue.Pointer;
            const bool fixedArray = IsCxxFixedArrayArgument(arg);
            llvm::Type* valueType = arg.Primary != nullptr ? arg.Primary->getType() : arg.BaseType;
            // An arithmetic result keeps its C++ type (`l + 1` is `long`, not the i64 TypeName).
            if (std::string arith = CxxArithIdentityForArgument(arg, valueType); !arith.empty())
                type = arith;
            // The declared primitive identity outranks the machine-type guess below, which
            // cannot tell `char` from `i8` or `long` from `i64`.
            if (type.empty()) type = DeclaredPrimitiveIdentityForCxxArgument(arg, valueType);
            if (type.empty())
            {
                if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                    constant != nullptr && IsStringLiteralConstant(constant))
                {
                    type = "char";
                    pointer = true;
                }
                else if (valueType != nullptr && valueType->isFloatTy()) type = "float";
                else if (valueType != nullptr && valueType->isDoubleTy()) type = "double";
                else if (valueType != nullptr && valueType->isIntegerTy())
                {
                    const unsigned bits = valueType->getIntegerBitWidth();
                    type = bits == 1 ? "bool" : bits <= 8 ? "i8" : bits <= 16 ? "short"
                         : bits <= 32 ? "int" : "i64";
                }
                else if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(valueType))
                    type = st->getName().str();
                if (type.empty()) type = arg.InferSourceTypeName;
            }
            if (pointer)
            {
                type += "*";
                // `&p` over a `T*` is a `T**` prvalue: its recorded depth is the second star.
                if (arg.TypeAndValue.ValuePointerDepth() >= 3)
                    type.append(arg.TypeAndValue.ValuePointerDepth() - 1, '*');
                else if (arg.TypeAndValue.ElemPointer
                    || (arg.IsCxxAddressOfPointerValue && arg.TypeAndValue.PointerDepth >= 2))
                    type += "*";
            }
            if (fixedArray) type += "*";
            return type;
        };

        auto enumSpelling = [&](const TypeAndValue& type, std::string& spelling) {
            std::string key = ResolveEnumTypeName(type.TypeName);
            if (key.empty() && enumBackingTypes.count(type.TypeName) != 0)
                key = type.TypeName;
            if (key.empty() && type.IsScopedEnum) key = type.TypeName;
            if (key.empty()) return false;
            if (!type.Pointer && !type.ElemPointer && CxxCflatEnumBackingSpelling(key, spelling))
                return true;
            if (auto it = cxxCflatToCxxSpelling_.find(key); it != cxxCflatToCxxSpelling_.end())
                spelling = it->second;
            else
            {
                // An unnamed enum's CFlat key is not C++: spell its alias.
                spelling = CxxUnnamedEnumTypeSpelling(key);
                if (spelling.empty()) spelling = key;
                for (size_t pos = 0; (pos = spelling.find('.', pos)) != std::string::npos; pos += 2)
                    spelling.replace(pos, 1, "::");
            }
            return true;
        };

        // A scalar-reference overload set is resolved by clang alone: its refusal is the answer,
        // so it is reported like a declared wrapper's. A blanked primitive TypeName is respelled.
        std::vector<TypeAndValue> argumentTypes;
        for (const NamedVariable& argument : arguments)
        {
            TypeAndValue type = argument.TypeAndValue;
            if (type.TypeName.empty() && !type.Pointer) type.TypeName = cflatTypeOf(argument);
            argumentTypes.push_back(std::move(type));
        }
        forwardsScalarReference = CxxCtorForwardsScalarReference(typeName, argumentTypes);
        declaredWrapperCtor = declaredWrapperCtor || forwardsScalarReference;
        if (std::any_of(arguments.begin(), arguments.end(), [](const NamedVariable& arg) {
                return arg.IsCxxAddressOfPointerValue && arg.Storage == nullptr;
            }))
            declaredWrapperCtor = declaredWrapperCtor || CxxConstructorNeedsClangResolution(
                typeName, nullptr, argumentTypes, &arguments, /*allowExplicit*/ true, nullptr);

        std::vector<std::string> parameterSpellings;
        std::vector<std::string> callArguments;
        std::vector<size_t> literalArrayParams;   // wrapper parameters holding a string literal
        parameterSpellings.push_back(ownerSpelling + " *");
        // The C++ spelling of a null pointer constant: the integer literal 0 in the suffix of its
        // type (a zero macro folds to a constant, so its declared type is the key), else empty.
        const auto nullConstantSpelling = [&](const NamedVariable& arg) -> std::string {
            if (!IsNullPointerConstantArgument(arg, true)) return {};
            return CxxZeroLiteralSpelling(arg.IsCxxMacroGlobal ? arg.TypeAndValue.TypeName
            : arg.LiteralIdentity.get());
        };
        const auto declaredPointerType = [&](const NamedVariable& arg) {
            TypeAndValue type = arg.HasOriginalArgumentType
            ? arg.OriginalArgumentType.get() : arg.TypeAndValue;
            auto restoreDeclaredCv = [&](const TypeAndValue& declared) {
                if (!type.Pointer || !declared.Pointer
                    || type.ValuePointerDepth() != declared.ValuePointerDepth())
                    return;
                if (!type.TypeName.empty() && !declared.TypeName.empty()
                    && ResolveTypeAlias(type.TypeName) != ResolveTypeAlias(declared.TypeName))
                    return;
                const int depth = type.ValuePointerDepth();
                const uint32_t pointeeMask = TypeAndValue::ConstBitsBelow(depth);
                type.ConstMask = (type.ConstMask & ~pointeeMask)
                    | (declared.ConstMask & pointeeMask);
                type.CxxVolatileMask |= declared.CxxVolatileMask;
                type.IsCxxPointeeVolatile = type.IsCxxPointeeVolatile
                    || declared.IsCxxPointeeVolatile;
                if (type.TypeName.empty()) type.TypeName = declared.TypeName;
            };
            if (!arg.CallerName.empty())
                if (const NamedVariable* live = FindLiveNamedVariable(arg.CallerName))
                    restoreDeclaredCv(live->TypeAndValue);
            if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(arg.Storage))
                for (const auto& [name, owner] : globalNamedVariable)
                    if (owner == global)
                        if (auto typed = globalVariableTypes.find(name);
                            typed != globalVariableTypes.end())
                            restoreDeclaredCv(typed->second);
            return type;
        };
        const auto declaredPointeeConst = [&](const NamedVariable& arg) {
            const TypeAndValue type = declaredPointerType(arg);
            return type.PointeeConstBit() || (type.PointeeConstMask() & 1u) != 0;
        };
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            const NamedVariable& arg = arguments[i];
            const bool stringLiteral = [&] {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                return constant != nullptr && IsStringLiteralConstant(constant);
            }();
            if (IsUnwrappedFatClosure(arg))
                return giveUp("a capturing closure argument was not prepared for C++");
            // A named function crosses as its pointer and is re-spelled as the function lvalue (REFFN2).
            std::string armText;
            const bool conditionalFunction = arg.Storage == nullptr && !IsCxxFunctionDesignatorArgument(arg)
                && CxxConditionalFunctionArms(arg.Primary, armText);
            if (IsCxxFunctionDesignatorArgument(arg) || conditionalFunction)
            {
                // A conditional over functions takes its signature from one leaf (all leaves share it).
                TypeAndValue functionType = arg.TypeAndValue;
                const llvm::Function* leaf = IsCxxFunctionDesignatorArgument(arg)
                    ? llvm::dyn_cast<llvm::Function>(arg.Primary->stripPointerCasts())
                    : UniformConditionalLeaf(arg.Primary);
                if (leaf != nullptr)
                    if (const FunctionSymbol* symbol = FindSymbolForFunction(leaf))
                        functionType = FuncPtrSigOfSymbol(*symbol);
                std::string fnSpelling;
                if (!CxxThinFunctionPointerSpelling(functionType, fnSpelling))
                    return giveUp("a function argument has no C++ spelling");
                parameterSpellings.push_back(std::move(fnSpelling));
                callArguments.push_back("(*p" + std::to_string(i + 1) + ")");
                continue;
            }
            std::string cflatType = cflatTypeOf(arg);
            if (cflatType.empty())
            {
                return giveUp("a constructor argument type cannot be spelled in C++");
            }
            std::string spelling;
            if (!arg.RareFields.get().CxxClosureSignature.empty())
            {
                // A CFlat closure: the class is constructed from the owning __cflat_closure<>.
                parameterSpellings.push_back("void *");
                callArguments.push_back(CxxClosureCallArgument(arg, "p" + std::to_string(i + 1)));
                continue;
            }
            // A literal is its own `const char[N]` lvalue, as on the free path, so clang ranks an
            // array-reference constructor against a pointer one exactly as at the source site.
            if (std::string literalArray = stringLiteral
                    ? CxxStringLiteralArrayLvalue(arg, i + 1) : std::string();
                !literalArray.empty())
            {
                literalArrayParams.push_back(i + 1);
                parameterSpellings.push_back("const char *");
                callArguments.push_back(std::move(literalArray));
                continue;
            }
            if (IsCxxNullTypedArgument(arg))
                spelling = "std::nullptr_t";
            const bool fixedArray = IsCxxFixedArrayArgument(arg);
            std::vector<uint64_t> arrayDimensions;
            if (fixedArray && arg.TypeAndValue.ConstArraySize != 0)
            {
                arrayDimensions.push_back(arg.TypeAndValue.ConstArraySize);
                arrayDimensions.insert(arrayDimensions.end(),
                    arg.TypeAndValue.Rare.get().ConstInnerDimensions.begin(),
                    arg.TypeAndValue.Rare.get().ConstInnerDimensions.end());
            }
            else if (fixedArray)
            {
                llvm::Type* arrayType = arg.BaseType;
                while (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(arrayType))
                {
                    arrayDimensions.push_back(array->getNumElements());
                    arrayType = array->getElementType();
                }
            }
            const bool preserveArrayShape = fixedArray && !arrayDimensions.empty()
                && std::all_of(arrayDimensions.begin(), arrayDimensions.end(),
                               [](uint64_t size) { return size != 0; });
            if (preserveArrayShape)
            {
                std::string elementType = cflatType;
                if (elementType.empty() || elementType.back() != '*')
                    return giveUp("a fixed-array constructor argument has no element type");
                elementType.pop_back();
                if (!CxxSpellingForCflatType(elementType, spelling))
                    return giveUp("a fixed-array constructor argument type has no C++ spelling");
                if (declaredPointeeConst(arg) && !spelling.starts_with("const "))
                    spelling = "const " + spelling;
                spelling += " " + std::string(kArrayReferenceParameterMarker);
                for (uint64_t size : arrayDimensions)
                    spelling += std::format("[{}]", size);
            }
            else if ((arg.TypeAndValue.TypeName == "char" && arg.TypeAndValue.Pointer
                    && arg.IsRvalue) || stringLiteral)
                spelling = "const char *";
            const std::string unnamedEnumType = CxxUnnamedEnumArgumentTypeSpelling(arg);
            if (!unnamedEnumType.empty()) spelling = unnamedEnumType;
            else if (spelling.empty() && !CxxThinFunctionPointerSpelling(arg.TypeAndValue, spelling)
                     && !enumSpelling(arg.TypeAndValue, spelling)
                     && !CxxSpellingForCflatType(cflatType, spelling))
            {
                return giveUp("a constructor argument type has no C++ spelling");
            }
            const bool namedLvalue = arg.Storage != nullptr
                || (!arg.CallerName.empty() && FindVariableStorage(arg.CallerName).Storage != nullptr);
            std::string callArgument = "p" + std::to_string(i + 1);
            const std::string* unnamedEnumExpression = CxxUnnamedEnumExpression(arg.Storage);
            if (unnamedEnumExpression != nullptr)
                callArgument = *unnamedEnumExpression;
            if (!unnamedEnumType.empty() && unnamedEnumExpression == nullptr
                && !arg.IsRvalue && arg.TypeAndValue.IsConstObject()
                && !spelling.starts_with("const "))
                spelling = "const " + spelling;
            // An operator result can arrive with only its struct type: key on the resolved name.
            // A record that may not cross by value (an Eigen expression template has bases and
            // a user copy constructor) is forwarded by reference like a nontrivial one.
            const std::string& recordName = arg.TypeAndValue.TypeName.empty()
                ? cflatType : arg.TypeAndValue.TypeName;
            const bool classValue = !arg.TypeAndValue.Pointer && IsCxxRecord(recordName);
            if (classValue && (CxxReceiverCv(arg) & 2) != 0)
                PrependCv(spelling, "volatile ");
            if (classValue && CxxConstReceiverKind(arg) != 0 && !spelling.starts_with("const "))
                spelling = "const " + spelling;
            if (!arg.TypeAndValue.Pointer && IsCxxRecord(recordName)
                     && (namedLvalue || IsForeignNontrivialCxxClass(recordName)
                         || cxxTriviallyCopyableRecords_.count(recordName) == 0))
            {
                // A temporary stays an rvalue through the wrapper (`Seq(Lin(2, 3))` into a
                // forwarding `H&&`); an lvalue `T &` could not bind it at the call. An explicit
                // `move` of a named object is an xvalue for clang exactly as at the source site;
                // only a NAMED object is an lvalue when the front end flagged the value rvalue.
                const bool namedByName = !arg.CallerName.empty()
                    && FindVariableStorage(arg.CallerName).Storage != nullptr;
                if (arg.IsExplicitMove || (arg.IsRvalue && !namedByName)
                    || (!namedLvalue && IsCxxRvalueReferenceArgument(arg)))
                {
                    callArgument = "static_cast<" + spelling + " &&>(" + callArgument + ")";
                    spelling += " &&";
                }
                else
                {
                    // A volatile lvalue keeps its volatile in the wrapper: clang copies or binds it
                    // as the source site does (a copy ctor taking `const S&` refuses it).
                    spelling += " &";
                }
            }
            else if (!arg.TypeAndValue.Pointer && IsCxxRecord(arg.TypeAndValue.TypeName)
                     && IsCxxRvalueReferenceArgument(arg))
            {
                // The by-value copy of a temporary is still a temporary for clang.
                callArgument = "static_cast<" + spelling + " &&>(" + callArgument + ")";
            }
            else if (unnamedEnumExpression == nullptr && !arg.TypeAndValue.Pointer && !stringLiteral
                     && !IsCxxRecord(arg.TypeAndValue.TypeName))
            {
                // A scalar is forwarded with the caller's exact C++ type and value category, so
                // clang resolves the overload set as at the source site; `T&` never binds a
                // thunk local, and a converting temp is clang's own.
                llvm::Type* valueType = arg.Primary != nullptr ? arg.Primary->getType()
                                                               : arg.BaseType;
                const bool scalar = valueType != nullptr
                    && (valueType->isIntegerTy() || valueType->isFloatingPointTy());
                TypeAndValue spelled{ .TypeName = cflatType };
                // An lvalue borrows its slot only when that slot holds exactly the spelled type;
                // a converted value has no slot of its own and travels as an xvalue.
                if (scalar && !IsCxxRvalueReferenceArgument(arg) && GetType(spelled) == valueType)
                {
                    // T416: no constructor binds this position by reference, so it travels by value.
                    const auto recordEntry = cxxRecordEntries_.find(typeName);
                    // REFFN2: an aggregate paren-init element that is a reference member binds the slot itself.
                    bool aggregateReferenceElement = false;
                    if (recordEntry != cxxRecordEntries_.end() && recordEntry->second.isAggregate)
                    {
                        const size_t bases = CxxAggregateBaseCount(typeName);
                        if (i >= bases && i - bases < recordEntry->second.fields.size())
                            aggregateReferenceElement = CxxBraceFieldIsReference(
                                recordEntry->second.fields[i - bases].ctype);
                    }
                    if (recordEntry == cxxRecordEntries_.end() || aggregateReferenceElement
                        || CtorMayBindScalarByReference(recordEntry->second.members,
                            recordEntry->second.ctorTemplates, i, arguments.size()))
                    {
                        // A const object (MSVC's static constexpr ios_base::in) binds as `const T&`, as in clang,
                        // unless every viable constructor takes it as a mutable `T&` (refused with that reason).
                        if (arg.TypeAndValue.IsConstObject() && !spelling.starts_with("const ")
                            && recordEntry != cxxRecordEntries_.end() && !aggregateReferenceElement
                            && CtorMayBindScalarByReference(recordEntry->second.members,
                                recordEntry->second.ctorTemplates, i, arguments.size(), true))
                            spelling = "const " + spelling;
                        spelling += " &";
                    }
                }
                else if (scalar)
                {
                    callArgument = "static_cast<" + spelling + " &&>(" + callArgument + ")";
                    spelling += " &&";
                }
                else if (IsCxxNullTypedArgument(arg))
                {
                    // nullptr_t keeps its category: a literal is an rvalue, a named object an lvalue.
                    if (namedLvalue)
                        spelling += " &";
                    else
                    {
                        callArgument = "static_cast<std::nullptr_t &&>(" + callArgument + ")";
                        spelling += " &&";
                    }
                }
            }
            else if ((arg.TypeAndValue.Pointer
                      && (!arg.TypeAndValue.IsAlias || arg.TypeAndValue.IsCxxRefToPointer
                          || arg.TypeAndValue.ValuePointerDepth() >= 2)
                      && !arg.TypeAndValue.IsFunctionPointer
                      && !IsCxxFixedArrayArgument(arg))
                     || stringLiteral)
            {
                // Keep a pointer's caller slot or xvalue category across the ctor wrapper.
                const int pointerDepth = arg.TypeAndValue.ValuePointerDepth();
                if (pointerDepth >= 2)
                {
                    TypeAndValue pointerType = declaredPointerType(arg);
                    if (pointerType.TypeName.empty()) pointerType.TypeName = arg.InferSourceTypeName;
                    if (!CxxPointerTypeSpelling(pointerType, spelling))
                        return giveUp("a multi-level pointer constructor argument has no full C++ spelling");
                }
                else if (declaredPointeeConst(arg) && !spelling.starts_with("const "))
                    spelling = "const " + spelling;
                llvm::Value* movedPointerObject = arg.RarePtrs.get().CxxMovedPointerObject != nullptr
                    ? arg.RarePtrs.get().CxxMovedPointerObject
                    : arg.Storage != nullptr && IsCxxMovedScalarObject(arg) ? arg.Storage
                    : arg.IsExplicitMove ? arg.RarePtrs.get().MoveSourceStorage : nullptr;
                const size_t pointerStar = spelling.rfind('*');
                if (pointerStar != std::string::npos
                    && (arg.IsTopLevelConst || (movedPointerObject != nullptr
                        && CxxPointerObjectIsConst(arg, movedPointerObject)))
                    && spelling.find("const", pointerStar) == std::string::npos)
                    spelling.insert(pointerStar + 1, " const");
                if (pointerDepth < 2 && arg.TypeAndValue.IsCxxPointeeVolatile)
                    PrependCv(spelling, "volatile ");
                const bool xvalue = stringLiteral || IsCxxRvalueReferenceArgument(arg);
                if (arg.TypeAndValue.IsCxxRefToPointer && arg.TypeAndValue.CxxConstRef() && !xvalue)
                    spelling += " const";
                // VOLCV3: preserve top-level const-only pointer objects as well as const volatile ones.
                if (arg.TypeAndValue.CxxTopLevelConst || arg.TypeAndValue.CxxTopLevelVolatile)
                {
                    const bool constObject = (arg.TypeAndValue.CxxTopLevelConst
                        || (arg.TypeAndValue.CxxTopLevelVolatile && arg.IsTopLevelConst))
                        && spelling.find("const", spelling.rfind('*')) == std::string::npos;
                    if (constObject) spelling += " const";
                    if (arg.TypeAndValue.CxxTopLevelVolatile) spelling += " volatile";
                }
                if (xvalue)
                {
                    callArgument = "static_cast<" + spelling + " &&>(" + callArgument + ")";
                    spelling += " &&";
                }
                else
                    spelling += " &";
            }
            // A null pointer constant keeps its literal in the target call: a forwarded `int` is an
            // integral conversion to clang, so `(int*, double)` would lose to `(short, int)`.
            if (unnamedEnumExpression == nullptr)
            {
                if (std::string literal = nullConstantSpelling(arg); !literal.empty())
                    callArgument = std::move(literal);
            }
            parameterSpellings.push_back(std::move(spelling));
            callArguments.push_back(std::move(callArgument));
        }

        // A scalar reaching a reference parameter must be converted in the CALLER, or the
        // temporary dies with the thunk while the object still points at it. Which type that is
        // depends on clang's overload pick, so a mirror of the listed constructors (same parameter
        // lists, returning the parameter at the scalar's position) is resolved against the exact
        // caller types, and the wrapper parameter takes that type; the caller converts into it.
        // A position no mirror candidate can take keeps the exact forwarding type.
        std::string mirror;
        const std::vector<std::string> exactParameterSpellings = parameterSpellings;
        const std::vector<std::string> exactCallArguments = callArguments;
        {
            // The mirror is FAITHFUL to clang's candidate set or it does not exist: every
            // constructor of the right arity (templates, defaults and `...` included) is
            // declared with its access and deleted-ness; a candidate that cannot be spelled
            // (or a parameter pack) drops the whole mirror, and the wrapper then forwards the
            // exact types so clang's diagnostic names the real problem.
            struct MirrorCandidate
            {
                std::string head;                  // template head, empty for a plain constructor
                std::vector<std::string> params;
                std::vector<bool> defaulted;
                bool variadic = false;
                bool deleted = false;
                int access = 0;
            };
            std::vector<MirrorCandidate> mirrorCandidates;
            bool mirrorOk = true;
            // An unnamed type has no spelling outside its own declaration.
            const auto unnamed = [](const std::string& spelling) {
                return spelling.find("(unnamed") != std::string::npos
                    || spelling.find("(anonymous") != std::string::npos
                    || spelling.find("(lambda") != std::string::npos;
            };
            std::set<std::string> visited;
            std::function<void(const std::string&)> collect = [&](const std::string& name) {
                if (!visited.insert(name).second || !mirrorOk) return;
                const CxxClassInfo* info = GetCxxClassInfo(name);
                if (info == nullptr) return;
                // The RAW record lists every constructor with clang's canonical parameter
                // spellings; the mapped list drops deleted, non-public and variadic ones.
                auto raw = cxxRecordEntries_.find(name);
                if (raw == cxxRecordEntries_.end())
                {
                    const size_t specialization = name.find('$');
                    if (specialization != std::string::npos)
                        raw = cxxRecordEntries_.find(name.substr(0, specialization));
                }
                if (raw == cxxRecordEntries_.end()) { mirrorOk = false; return; }
                for (const auto& c : Pin(raw->second.members))
                {
                    if (c.kind != cflat_cinterop::RawCxxMember::Constructor) continue;
                    // A copy/move constructor only takes a scalar through a user-defined
                    // conversion, which never outranks a viable listed candidate.
                    if (c.isCopyCtor || c.isMoveCtor || (copyInit && c.isExplicit)) continue;
                    const size_t named = c.paramTypes.size() - 1;
                    MirrorCandidate candidate;
                    candidate.variadic = c.variadic;
                    candidate.deleted = c.isDeleted;
                    candidate.access = c.access;
                    // Arity: a trailing default fills a missing argument, `...` takes extras.
                    bool viable = c.variadic ? named <= arguments.size() : named >= arguments.size();
                    bool spellable = true;
                    for (size_t i = 1; i < c.paramTypes.size(); ++i)
                    {
                        const bool defaulted = i < c.defaultArgs.size() && !c.defaultArgs[i].kind.empty();
                        candidate.defaulted.push_back(defaulted);
                        if (i > arguments.size() && !defaulted) viable = false;
                        const std::string& one = c.paramTypes[i];
                        spellable = spellable && !one.empty() && !unnamed(one);
                        // A listed template PATTERN (dependent spelling): the template list
                        // below declares it with its own head.
                        if (one.find("-parameter-") != std::string::npos) viable = false;
                        candidate.params.push_back(one);
                    }
                    if (!viable) continue;
                    if (!spellable) { mirrorOk = false; return; }
                    mirrorCandidates.push_back(std::move(candidate));
                }
                // A constructor template is redeclared with its own head; its deduction and
                // SFINAE then run in the mirror as at the source site. A parameter pack has
                // no single position to answer for, so such a set is not mirrored.
                for (const auto& t : raw->second.ctorTemplates)
                {
                    if (copyInit && t.isExplicit) continue;
                    MirrorCandidate candidate;
                    candidate.head = t.head;
                    candidate.variadic = t.variadic;
                    candidate.deleted = t.isDeleted;
                    candidate.access = t.access;
                    candidate.params = t.paramTypes;
                    bool viable = t.variadic ? t.paramTypes.size() <= arguments.size()
                                             : t.paramTypes.size() >= arguments.size();
                    for (size_t i = 0; i < t.paramTypes.size(); ++i)
                    {
                        const bool defaulted = i < t.defaulted.size() && t.defaulted[i] != 0;
                        candidate.defaulted.push_back(defaulted);
                        if (i >= arguments.size() && !defaulted) viable = false;
                        if (t.paramTypes[i].find("...") != std::string::npos
                            || unnamed(t.paramTypes[i]))
                            viable = false, mirrorOk = false;
                    }
                    if (!mirrorOk) return;
                    if (viable) mirrorCandidates.push_back(std::move(candidate));
                }
                // An inherited `using Base::Base` constructor is listed on the base only.
                if (std::none_of(raw->second.members.begin(), raw->second.members.end(),
                                 [](const cflat_cinterop::RawCxxMember& member) {
                                     return member.kind == cflat_cinterop::RawCxxMember::Constructor
                                         && member.requiresConstructorWrapper && !member.variadic;
                                 }))
                    return;
                for (const auto& base : info->bases)
                    if (base.access == cflat_cinterop::AccessPublic) collect(base.name);
            };
            std::vector<size_t> scalarPositions;
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                const NamedVariable& arg = arguments[i];
                llvm::Type* valueType = arg.Primary != nullptr ? arg.Primary->getType()
                                                               : arg.BaseType;
                if (!arg.TypeAndValue.Pointer && !IsCxxRecord(arg.TypeAndValue.TypeName)
                    && valueType != nullptr
                    && (valueType->isIntegerTy() || valueType->isFloatingPointTy())
                    && parameterSpellings[i + 1].ends_with("&")
                    && nullConstantSpelling(arg).empty())
                    scalarPositions.push_back(i);
            }
            if (!scalarPositions.empty()) collect(typeName);
            if (!mirrorOk) mirrorCandidates.clear();
            // Only a REFERENCE pick needs the caller-side conversion; a by-value parameter
            // converts inside the wrapper as before, so the mirror exists only for a set that
            // can bind a scalar position by reference.
            bool referenceAtScalar = false;
            for (const auto& candidate : mirrorCandidates)
                for (size_t pos : scalarPositions)
                    referenceAtScalar = referenceAtScalar
                        || (pos < candidate.params.size() && candidate.params[pos].ends_with("&"));
            if (!scalarPositions.empty() && referenceAtScalar)
            {
                // Exact caller types: `U &` for an lvalue, `U` for an rvalue (declval gives `U &&`).
                std::vector<std::string> exact;
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    std::string spelling = parameterSpellings[i + 1];
                    const bool xvalue = callArguments[i].starts_with("static_cast<")
                        || !nullConstantSpelling(arguments[i]).empty();
                    if (spelling.ends_with(" &&")) spelling.resize(spelling.size() - 3);
                    else if (spelling.ends_with(" &")) spelling.resize(spelling.size() - 2);
                    // A const scalar lvalue keeps its const: a `const T&` ctor ties it, a `T&&` ctor deduces `const T`.
                    // A folded header const global names its const object even without lvalue provenance;
                    // CONSTKO: so does a folded CFlat const global read (`K k = gc;`).
                    const bool constLvalue = !xvalue && !arguments[i].TypeAndValue.Pointer
                        && !IsCxxRecord(arguments[i].TypeAndValue.TypeName) && !spelling.starts_with("const ")
                        && ((arguments[i].TypeAndValue.IsConstObject() && IsProvenCxxScalarLvalue(arguments[i]))
                            || IsCxxFoldedConstObject(arguments[i]) || IsFoldedConstGlobalRead(arguments[i]));
                    if (constLvalue) spelling = "const " + spelling;
                    exact.push_back(xvalue ? spelling : spelling + " &");
                }
                // One mirror per wrapper: the same exact types can reach two wrappers.
                std::string key = "mirror" + typeName + (copyInit ? "|copy" : "|direct");
                for (const auto& e : exact) key += "|" + e;
                for (const auto& p : parameterSpellings) key += "|" + p;
                for (const auto& c : callArguments) key += "|" + c;
                const std::string ns = std::format("__cflat_sel_{:016x}", HashWrapperKey(key));
                // `arg<P, E>`: P is the pick, E the exact caller type. A by-value pick takes the
                // caller's scalar by value at the boundary and converts to P inside as a prvalue
                // (one construction, no copy); `X &` binds as is; `X &&` takes
                // `const X &` at the boundary (the caller materializes the converted temporary)
                // and is cast back to `X &&` inside.
                mirror = "namespace " + ns + " {\ntemplate <class U> U && declval();\n"
                    "template <class T> struct rr { using t = T; };\n"
                    "template <class T> struct rr<T &> { using t = T; };\n"
                    "template <class T> struct rr<T &&> { using t = T; };\n"
                    "template <class P, class E> struct arg { using param = typename rr<E>::t; using mutref = typename rr<E>::t &; using cast = P; };\n"
                    "template <class X, class E> struct arg<X &, E> { using param = X &; using mutref = X &; using cast = X &; };\n"
                    "template <class X, class E> struct arg<X &&, E> { using param = const X &; using mutref = X &; using cast = X &&; };\n";
                std::string declvals;
                for (size_t i = 0; i < exact.size(); ++i)
                    declvals += (i != 0 ? ", " : "") + std::string("declval<") + exact[i] + ">()";
                for (size_t pos : scalarPositions)
                {
                    const std::string fallback = callArguments[pos].starts_with("static_cast<")
                        ? exact[pos] + " &&" : exact[pos];
                    // The candidates live in a class so a private or protected constructor
                    // keeps its access; access failure and `= delete` are substitution
                    // failures, so such a pick falls back to exact forwarding and the real
                    // constructor call carries clang's diagnostic. A deleted or inaccessible
                    // pick is never silently replaced by the next-best candidate.
                    const std::string sel = std::format("sel_{}", pos);
                    mirror += "struct " + sel + " {\n";
                    std::set<std::string> declared;
                    for (const auto& candidate : mirrorCandidates)
                    {
                        // A `...` position converts by value: its exact type is the pick.
                        // Parameters stay abstract declarators (`const T (&)[N]` names no
                        // parameter); the trailing return repeats the position's type-id.
                        std::string decl = candidate.head + (candidate.head.empty() ? "" : " ")
                                         + "static auto sel(";
                        for (size_t i = 0; i < candidate.params.size(); ++i)
                        {
                            decl += (i != 0 ? ", " : "") + candidate.params[i];
                            if (candidate.defaulted[i])
                                decl += " = declval<" + candidate.params[i] + ">()";
                        }
                        if (candidate.variadic) decl += candidate.params.empty() ? "..." : ", ...";
                        decl += ") -> " + (pos < candidate.params.size() ? candidate.params[pos]
                                                                          : fallback);
                        decl += candidate.deleted ? " = delete;\n" : ";\n";
                        if (!declared.insert(decl).second) continue;
                        mirror += candidate.access == cflat_cinterop::AccessPrivate ? "private: "
                                : candidate.access == cflat_cinterop::AccessProtected ? "protected: "
                                : "public: ";
                        mirror += decl;
                    }
                    mirror += "};\n";
                    // A null pointer constant is spelled as its literal in both pick overloads, so clang
                    // ranks it as a null pointer conversion (a declval<int> prvalue would not be).
                    std::string pickTemplate;
                    std::string pickParams;
                    std::string selArguments;
                    for (size_t k = 0; k < exact.size(); ++k)
                    {
                        const std::string literal = nullConstantSpelling(arguments[k]);
                        pickTemplate += (k != 0 ? ", " : "") + std::string("class A")
                            + std::to_string(k);
                        pickParams += ", A" + std::to_string(k) + "&& a" + std::to_string(k);
                        selArguments += (k != 0 ? ", " : "") + (literal.empty()
                            ? "static_cast<A" + std::to_string(k) + "&&>(a" + std::to_string(k) + ")"
                            : literal);
                    }
                    mirror += std::format(
                        "template <{0}> auto pick_{1}(int{2}) -> decltype({3}::sel({4}));\n"
                        "template <{0}> auto pick_{1}(long{2}) -> {5};\n"
                        "using P_{1} = decltype(pick_{1}(0, {6}));\n",
                        pickTemplate, pos, pickParams, sel, selArguments, fallback, declvals);
                    const std::string pick = ns + "::arg<" + ns + "::P_" + std::to_string(pos)
                                           + ", " + fallback + ">";
                    parameterSpellings[pos + 1] = pick + "::param";
                    callArguments[pos] = "static_cast<" + pick + "::cast>(const_cast<" + pick
                                       + "::mutref>(p" + std::to_string(pos + 1) + "))";
                }
                mirror += "}\n";
            }
        }

        std::string wrapperSource;
        const auto namedParameter = [](std::string spelling, const std::string& name) {
            const size_t arrayReference = spelling.find(kArrayReferenceParameterMarker);
            if (arrayReference != std::string::npos)
            {
                spelling.replace(arrayReference, kArrayReferenceParameterMarker.size(),
                                 "(&" + name + ")");
                return spelling;
            }
            return spelling + " " + name;
        };
        auto compose = [&](const std::vector<std::string>& params,
                           const std::vector<std::string>& args, const std::string& sel) {
            std::string targetCall = ownerSpelling + "(";
            for (size_t i = 0; i < args.size(); ++i)
            {
                if (i != 0) targetCall += ", ";
                targetCall += args[i];
            }
            targetCall += ")";
            // Copy-initialization through a returning lambda: `return p1;` refuses an explicit
            // constructor, and the prvalue initializes *p0 directly (guaranteed elision).
            if (copyInit && args.size() == 1)
                targetCall = ownerSpelling + "([&]() -> " + ownerSpelling + " { return "
                           + args[0] + "; }())";
            std::string hashKey = "variadic_ctor" + typeName + targetCall + sel;
            for (const auto& param : params) hashKey += param;
            wrapperName = std::format("__cflat_ctor_{:016x}", HashWrapperKey(hashKey));
            cxxDiagnosticWrappers_[wrapperName] = { DisplayCxxClassName(typeName), typeName };
            wrapperSource = "extern \"C\" __attribute__((weak)) void " + wrapperName + "(";
            for (size_t i = 0; i < params.size(); ++i)
            {
                if (i != 0) wrapperSource += ", ";
                wrapperSource += namedParameter(params[i], "p" + std::to_string(i));
            }
            // `::new`: a class-scope operator new hides the global placement form (T247).
            wrapperSource += ") { ::new (p0) " + targetCall + "; }\n";
            if (verbose) std::cout << "[verbose]   generated ctor wrapper: " << sel << wrapperSource;
        };
        compose(parameterSpellings, callArguments, mirror);
        std::vector<std::string> generatedTypeArguments{ typeName };
        for (const NamedVariable& argument : arguments)
            generatedTypeArguments.push_back(cflatTypeOf(argument));
        std::string generatedTypeSource;
        std::set<size_t> generatedDependencyGroups;
        std::unordered_set<std::string> incompleteTypes;
        GeneratedCxxDefinitionsFor(generatedTypeArguments, generatedTypeSource,
                                   generatedDependencyGroups, incompleteTypes);
        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end())
        {
            return giveUp("the C++ class's import group is unavailable");
        }
        // C++ argument types (std::function from <functional>) bring their own import group:
        // the wrapper names them, and the class's header need not include theirs.
        auto collectArgumentGroups = [&](auto&& self, const std::string& type) -> void {
            std::string base = type;
            while (!base.empty() && base.back() == '*') base.pop_back();
            if (auto owner = cxxTypeOwnerGroup_.find(base);
                owner != cxxTypeOwnerGroup_.end() && owner->second != groupIt->second
                && owner->second < cxxImportGroups_.size()
                && !cxxImportGroups_[owner->second].headers.empty())
                generatedDependencyGroups.insert(owner->second);
            TypeSpelling parsed;
            if (!DemangleType(*this, base, parsed)) return;
            for (const auto& arg : parsed.args)
                self(self, MangleType(*this, arg));
        };
        for (const NamedVariable& argument : arguments)
            collectArgumentGroups(collectArgumentGroups, cflatTypeOf(argument));
        std::vector<size_t> dependencyGroups(generatedDependencyGroups.begin(),
                                             generatedDependencyGroups.end());
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName,
                                                          dependencyGroups);
        if (group.headers.empty())
        {
            return giveUp("the C++ class's import group is unavailable");
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        const bool allowIncremental = true;
        bool requested = RequestGeneratedCxxWrapper(group, generatedTypeSource + mirror + wrapperSource,
                                                    wrapperName, "VARIADIC_CTOR", bound, wrapperError,
                                                    incompleteTypes.empty(), allowIncremental);
        bool requestedWithMirror = requested;
        std::vector<std::string> exactSpellingsCopy = exactParameterSpellings;
        if (!requested && !mirror.empty())
        {
            // A mirror clang cannot compile (a spelling that does not round-trip) must not
            // refuse the call: the exact forwarding wrapper is the answer then. A real
            // refusal (deleted, inaccessible, no match) repeats on it with clang's diagnostic.
            compose(exactParameterSpellings, exactCallArguments, "");
            std::string retryError;
            requested = RequestGeneratedCxxWrapper(group, generatedTypeSource + wrapperSource,
                                                   wrapperName, "VARIADIC_CTOR", bound, retryError,
                                                   incompleteTypes.empty(), allowIncremental);
            if (!requested) wrapperError = retryError;
        }
        if (!requested)
        {
            lastCxxVariadicCtorClangRefused_ = !lastCxxWrapperNoViableAtRequest_;
            // LVPAR2: a listed pick for a scoped enum (ranked as int) is no fallback: clang's
            // "no viable" stands. A listed refusal keeps its own diagnostic.
            if (scopedEnumArgument && !declaredWrapperCtor && lastCxxWrapperNoViableAtRequest_)
            {
                std::vector<TypeAndValue> listedTypes;
                for (const NamedVariable& argument : arguments) listedTypes.push_back(argument.TypeAndValue);
                std::string listedWhy;
                if (SelectCxxConstructor(typeName, listedTypes, listedWhy, /*allowNumericConversions*/ true,
                                         &arguments) != nullptr)
                {
                    declaredWrapperCtor = true;
                    lastCxxVariadicCtorClangRefused_ = true;
                }
            }
            if (noViableCandidate != nullptr)
                *noViableCandidate = lastCxxWrapperNoViableAtRequest_;
            // Clang selected a constructor whose body failed to instantiate: its refusal stands.
            if (wrapperError.starts_with("clang: "))
            {
                error = wrapperError;
                return false;
            }
            if (forwardsScalarReference)
                error = std::format("has no constructor that binds these arguments (clang: {})",
                                    FirstCxxErrorLine(wrapperError));
            else if (declaredWrapperCtor || wrapperError.find("ambiguous") != std::string::npos)
                error = std::format("C++ variadic constructor call '{}' does not match (clang: {})",
                                    typeName, FirstCxxErrorLine(wrapperError));
            return false;
        }
        // The selected constructor binds `X *const &` to a literal's decayed pointer: that
        // temporary dies with the wrapper frame, so the caller's slot is passed instead.
        if (!literalArrayParams.empty())
        {
            // The spellings and calls of the request that succeeded (the mirror's, else the exact retry).
            const std::string usedMirror = requestedWithMirror ? mirror : std::string();
            std::vector<std::string>& spellings = requestedWithMirror
                ? parameterSpellings : exactSpellingsCopy;
            // Calls indexed like the spellings (the receiver `p0` first), as the retarget expects.
            std::vector<std::string> calls{ "p0" };
            for (const std::string& call : requestedWithMirror ? callArguments : exactCallArguments)
                calls.push_back(call);
            auto makeInput = [&](const std::vector<std::string>& retargetCalls, std::string& name) {
                compose(spellings, std::vector<std::string>(retargetCalls.begin() + 1, retargetCalls.end()),
                        usedMirror);
                name = wrapperName;
                return generatedTypeSource + usedMirror + wrapperSource;
            };
            auto request = [&](const std::string& name, const std::string& input, CSigEntry& out,
                               std::string& requestError) {
                return RequestGeneratedCxxWrapper(group, input, name, "VARIADIC_CTOR", out,
                                                  requestError, incompleteTypes.empty(),
                                                  allowIncremental);
            };
            std::string retargetError;
            if (!RetargetCxxLiteralPointerTemporaries(bound, literalArrayParams, spellings, calls,
                                                      makeInput, request,
                                                      DisplayCxxClassName(typeName), wrapperName,
                                                      retargetError))
            {
                error = retargetError;
                return false;
            }
        }
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, group.headers.front());
        if (auto it = functionTable.find(wrapperName); it != functionTable.end())
            for (auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                {
                    symbol.IsCxxConstructorForwardingWrapper = true;
                    return true;
                }
        return giveUp("the generated C++ variadic constructor wrapper could not be registered");
}

bool LLVMBackend::RequestCxxOperatorArrow(const std::string& typeName, std::string& error)
{
        error.clear();
        if (HasArrowOverloadFor(typeName)) return true;

        std::function<const cflat_cinterop::RawCxxMember*(
            const std::string&, std::set<std::string>&)> findArrow;
        findArrow = [&](const std::string& name, std::set<std::string>& seen)
            -> const cflat_cinterop::RawCxxMember* {
            if (!seen.insert(name).second) return nullptr;
            auto record = cxxRecordEntries_.find(name);
            auto findMember = [&](const auto& candidate)
                -> const cflat_cinterop::RawCxxMember* {
                if (candidate == cxxRecordEntries_.end()) return nullptr;
                for (const auto& member : Pin(candidate->second.members))
                    if (member.kind == cflat_cinterop::RawCxxMember::Instance
                        && member.name == "operator->"
                        && member.access == cflat_cinterop::AccessPublic)
                        return &member;
                return nullptr;
            };
            if (const auto* member = findMember(record)) return member;
            if (record == cxxRecordEntries_.end()
                || findMember(record) == nullptr)
            {
                const size_t specialization = name.find('$');
                if (specialization != std::string::npos)
                    if (const auto* member = findMember(
                            cxxRecordEntries_.find(name.substr(0, specialization))))
                        return member;
            }
            auto info = cxxClasses_.find(name);
            if (info == cxxClasses_.end()) return nullptr;
            for (const auto& base : info->second.bases)
                if (base.access == cflat_cinterop::AccessPublic)
                    if (const auto* member = findArrow(base.name, seen)) return member;
            return nullptr;
        };

        std::set<std::string> seen;
        if (findArrow(typeName, seen) == nullptr)
            return false;
        std::string ownerSpelling;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            error = "the C++ class type is not registered";
            return false;
        }

        const uint64_t hash = HashWrapperKey(typeName + "|operator->");
        const std::string wrapperName = std::format("__cflat_arrow_{:016x}", hash);
        const std::string wrapperSource =
            "extern \"C\" __attribute__((weak)) auto " + wrapperName + "(" + ownerSpelling
            + " * p0) { return p0->operator->(); }\n";

        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName);
        if (group.headers.empty())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "OPERATOR_ARROW",
                                         bound, wrapperError))
        {
            error = std::format("C++ operator-> wrapper for '{}' could not be generated: {}",
                                typeName, FirstCxxErrorLine(wrapperError));
            return false;
        }
        bound.name = "operator->";
        RegisterCSignatures({ bound }, group.headers.front());
        if (auto it = functionTable.find("operator->"); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                    return true;
        error = "the generated C++ operator-> wrapper could not be registered";
        return false;
}

bool LLVMBackend::RequestCxxConversionOperatorTemplate(const std::string& typeName,
        const std::string& targetType, bool receiverConst, bool allowExplicit,
        std::string& wrapperName, std::string& error, bool lvalueReference, bool rvalueReceiver)
{
        wrapperName.clear();
        error.clear();
        auto ownerGroup = cxxTypeOwnerGroup_.find(typeName);
        if (ownerGroup == cxxTypeOwnerGroup_.end())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        std::string ownerSpelling;
        std::string targetSpelling;
        // A "const " prefix spells a const pointee (`const int*`); CxxSpellingForCflatType takes the bare type.
        const bool constTarget = targetType.starts_with("const ");
        const std::string bareTarget = constTarget ? targetType.substr(6) : targetType;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling)
            || !CxxSpellingForCflatType(bareTarget, targetSpelling))
        {
            error = "the C++ conversion type is not spellable";
            return false;
        }
        if (constTarget) targetSpelling = "const " + targetSpelling;
        const std::string key = typeName + "|conversion-template|" + targetType + "|"
            + (receiverConst ? "const|" : "mutable|")
            + (allowExplicit ? "explicit" : "implicit") + (lvalueReference ? "|lref" : "")
            + (rvalueReceiver ? "|rvalue" : "");
        wrapperName = std::format("__cflat_convop_{:016x}", HashWrapperKey(key));
        if (!rvalueReceiver)
            cxxConversionTemplateRequests_[wrapperName] = { typeName, targetType, receiverConst, allowExplicit,
                                                            lvalueReference };
        // clang deduces `operator T&()` from the referent ([temp.deduct.conv] 1) and binds it directly.
        if (lvalueReference) targetSpelling += "&";
        const std::string receiverType = receiverConst ? "const " + ownerSpelling : ownerSpelling;
        // CXXCALL7: a temporary receiver is converted as the xvalue it is (its ref-qualifier decides).
        const std::string object = rvalueReceiver ? "static_cast<" + receiverType + "&&>(p0)" : "p0";
        const std::string body = allowExplicit
            ? "return static_cast<" + targetSpelling + ">(" + object + ");"
            : "return " + object + ";";
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) "
            + targetSpelling + " " + wrapperName + "(" + receiverType + (rvalueReceiver ? "&& p0) { " : "& p0) { ")
            + body + " }\n";
        CxxRequestGroup group = MakeCxxClassRequestGroup(ownerGroup->second, typeName);
        if (group.headers.empty())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                        "CONVERSION_OPERATOR_TEMPLATE", bound, error))
            return false;
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, group.headers.front());
        if (auto it = functionTable.find(wrapperName); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                    return true;
        error = "the generated C++ conversion operator wrapper could not be registered";
        return false;
}

/*
 * Import groups that could own a C++ base name, best first: groups that published the name,
 * then a system group whose header IS the name
 * (`std::vector` from `import cpp "vector"`), then groups that seeded the leading namespace or
 * anonymous class, then every other C++ group; import order within each tier. Only the first candidate that actually
 * declares the name is used.
 */
std::vector<size_t> LLVMBackend::CandidateCxxGroupsFor(const std::string& cxxBase)
{
        if (auto known = cxxTemplateOwnerGroup_.find(cxxBase);
            known != cxxTemplateOwnerGroup_.end())
            return { known->second };
        const size_t lastSep = cxxBase.rfind("::");
        const std::string leaf = lastSep == std::string::npos ? cxxBase : cxxBase.substr(lastSep + 2);
        const size_t firstSep = cxxBase.find("::");
        const std::string lead = firstSep == std::string::npos ? cxxBase : cxxBase.substr(0, firstSep);
        std::vector<size_t> published, byName, byNamespace, byAnonymousClass, rest;
        for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
        {
            const CxxImportGroup& g = cxxImportGroups_[i];
            if (g.publishedNames.count(cxxBase) != 0) { published.push_back(i); continue; }
            bool headerIsName = false;
            for (const auto& h : g.headers)
                headerIsName = headerIsName
                    || std::filesystem::path(h).filename().string() == leaf
                    || std::filesystem::path(h).stem().string() == leaf;
            if (headerIsName) { byName.push_back(i); continue; }
            if (g.namespaces.count(lead) != 0) { byNamespace.push_back(i); continue; }
            if (g.anonymousNamespaceClassNames.count(lead) != 0)
            { byAnonymousClass.push_back(i); continue; }
            rest.push_back(i);
        }
        std::vector<size_t> order = std::move(published);
        order.insert(order.end(), byName.begin(), byName.end());
        order.insert(order.end(), byNamespace.begin(), byNamespace.end());
        order.insert(order.end(), byAnonymousClass.begin(), byAnonymousClass.end());
        order.insert(order.end(), rest.begin(), rest.end());
        return order;
    }

/*
 * On-demand counterpart of the deferred signature binding above: a C++ free function is bound the
 * first time CFlat code looks its name up, requesting only the types ITS signature names. One
 * attempt per name - a signature that cannot be mapped stays unbound and the caller falls back to
 * the ordinary "undefined function" path.
 */
bool LLVMBackend::TryBindCxxFunction(const std::string& functionName)
{
        // Not gated on the name being unbound: one overload may have bound eagerly (its types
        // were already registered) while a sibling still needs its type requested, and an
        // incomplete overload set turns a precise diagnostic into "no overload matches".
        auto sigIt = cxxFunctionSignatures_.find(functionName);
        if (sigIt == cxxFunctionSignatures_.end()) return false;
        if (!cxxFunctionBindAttempts_.insert(functionName).second) return false;

        auto groupIt = cxxFunctionOwnerGroup_.find(functionName);
        if (groupIt == cxxFunctionOwnerGroup_.end()) return false;
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, {});
        if (group.headers.empty()) return false;
        CxxRequestGroupScope groupScope(*this, &group);

        std::vector<CSigEntry> bound;
        for (const CSigEntry& stored : sigIt->second)
        {
            cflat_cinterop::RawSig raw;
            raw.name = stored.name;
            raw.linkageName = stored.linkageName;
            raw.retType = stored.retSpelling;
            raw.paramTypes = stored.paramSpellings;
            raw.paramTemporaryTypes = stored.paramTemporarySpellings;
            raw.resultBorrowsBraceList = stored.resultBorrowsBraceList;
            raw.braceListElementTypes = stored.braceListElementSpellings;
            raw.calleeIdentity = stored.calleeIdentity;
            raw.ctorPick = stored.ctorPick;
            raw.paramBindKinds = stored.paramBindKinds;
            raw.conditionalArgumentKinds = stored.conditionalArgumentKinds;
            raw.closureKeptParams = stored.closureKeptParams;
            raw.ctorSelectedParams = stored.ctorSelectedParams;
            raw.selectedCalleeType = stored.selectedCalleeType;
            raw.selectedCalleeOwner = stored.selectedCalleeOwner;
            raw.selectedCalleeOwnerIsReceiver = stored.selectedCalleeOwnerIsReceiver;
            raw.selectedCalleeTemplateArgs = stored.selectedCalleeTemplateArgs;
            raw.selectedCalleeDefaults = stored.selectedCalleeDefaults;
            raw.selectedCalleeSymbol = stored.selectedCalleeSymbol;
            raw.selectedBodyCalleeSymbol = stored.selectedBodyCalleeSymbol;
            raw.selectedStaticCalleeType = stored.selectedStaticCalleeType;
            raw.selectedStaticCalleeIsTemplate = stored.selectedStaticCalleeIsTemplate;
            raw.selectedCalleeDeducedParams = stored.selectedCalleeDeducedParams;
            raw.selectedCalleeWrittenLevels = stored.selectedCalleeWrittenLevels;
            raw.selectedCalleeOperator = stored.selectedCalleeOperator;
            raw.builtinComma = stored.builtinComma;
            for (const TypeAndValue& param : stored.params)
                raw.paramNames.push_back(param.VariableName);
            raw.defaultArgs = stored.defaultArgs;
            raw.variadic = stored.variadic;
            raw.isCxx = stored.isCxx;
            raw.isDeleted = stored.isDeleted;
            raw.isTemplateSpecialization = stored.isTemplateSpecialization;
            raw.isNoexcept = stored.isNoexcept;
            // The EXTRACTOR's own refusal (a 'consteval' function, an uninstantiated
            // specialization) is a fact about the declaration, not about type mapping, so the
            // deferred remap must not drop it - same rule the cache-replay remap follows.
            raw.bindRefusal = stored.sourceBindRefusal;
            raw.abi = stored.abi;
            raw.file = stored.file;
            raw.line = stored.line;
            raw.col = stored.col;
            RequestCxxSignatureTypes(raw);
            CSigEntry mapped;
            if (!MapRawSig(raw, mapped)) continue;
            // Signature demand normally needs only a declaration. A by-value nested class of a
            // class-template specialization needs its owner's definition before it can be mapped.
            if (stored.sourceBindRefusal.empty()
                && (mapped.bindRefusal.find("return type '") != std::string::npos
                    || mapped.bindRefusal.find("has unsupported C++ type '") != std::string::npos))
            {
                std::set<std::string> requestedOwners;
                bool requestedDefinition = false;
                auto requestNestedTypeDefinition = [&](const std::string& spelling) {
                    std::string valueSpelling = spelling;
                    while (!valueSpelling.empty()
                           && std::isspace(static_cast<unsigned char>(valueSpelling.back())))
                        valueSpelling.pop_back();
                    if (valueSpelling.empty() || valueSpelling.back() == '*'
                        || valueSpelling.back() == '&')
                        return;
                    const size_t open = valueSpelling.find('<');
                    if (open == std::string::npos) return;
                    int depth = 0;
                    size_t close = std::string::npos;
                    for (size_t i = open; i < valueSpelling.size(); ++i)
                    {
                        if (valueSpelling[i] == '<') ++depth;
                        else if (valueSpelling[i] == '>' && --depth == 0)
                        {
                            close = i;
                            break;
                        }
                    }
                    if (close == std::string::npos
                        || valueSpelling.compare(close + 1, 2, "::") != 0)
                        return;
                    while (valueSpelling.starts_with("const ")
                           || valueSpelling.starts_with("volatile ")
                           || valueSpelling.starts_with("class ")
                           || valueSpelling.starts_with("struct ")
                           || valueSpelling.starts_with("union "))
                    {
                        const size_t space = valueSpelling.find(' ');
                        valueSpelling.erase(0, space + 1);
                    }
                    const std::string identity = CanonicalCxxForeignIdentity(valueSpelling);
                    if (identity.empty() || !requestedOwners.insert(identity).second)
                        return;
                    std::string requestError;
                    if (RequestCxxForeignType(identity, valueSpelling, requestError,
                                              /*needDefinitions*/ true,
                                              /*explicitInstantiation*/ true))
                        requestedDefinition = true;
                };
                requestNestedTypeDefinition(raw.retType);
                for (const std::string& spelling : raw.paramTypes)
                    requestNestedTypeDefinition(spelling);
                if (requestedDefinition)
                {
                    RequestCxxSignatureTypes(raw);
                    CSigEntry rebound;
                    if (MapRawSig(raw, rebound)) mapped = std::move(rebound);
                }
            }
            // A signature that is still unmappable keeps the wording of the refusal recorded at
            // import time: that one was built from the extractor's own parameter names, which a
            // remap from the stored spellings cannot reproduce.
            if (!mapped.bindRefusal.empty() && !stored.bindRefusal.empty())
                mapped.bindRefusal = stored.bindRefusal;
            if (!stored.sourceBindRefusal.empty())
                mapped.bindRefusal = stored.sourceBindRefusal;
            bound.push_back(std::move(mapped));
        }
        if (!bound.empty())
        {
            auto projectByValueType = [&](const TypeAndValue& type) {
                if (!type.TypeName.empty() && !type.Pointer && !type.IsAlias
                    && !type.IsInterface && !type.IsFunctionPointer
                    && IsCxxRecord(type.TypeName))
                    EnsureCxxRecordProjected(type.TypeName, false);
            };
            for (const CSigEntry& signature : bound)
            {
                projectByValueType(signature.ret);
                for (const TypeAndValue& param : signature.params) projectByValueType(param);
            }
            RegisterCSignatures(bound, group.headers.front());
        }
        return functionTable.find(functionName) != functionTable.end();
}

/*
 * A foreign identity is assembled directly from a C++ spelling (CxxForeignIdentity), not
 * through MangleGenericInstance, so the demangler has no argument count for it and every
 * diagnostic would print the raw mangled name (`std.array$int$.4`). Record the count here.
 */
void LLVMBackend::RememberCxxMangledArity(const std::string& cflatName,
                                          const std::string& cxxSpelling) const
{
        const size_t open = cxxSpelling.find('<');
        if (open == std::string::npos || cflatName.find('$') == std::string::npos) return;
        size_t depth = 0;
        size_t args = 1;
        std::vector<std::pair<size_t, size_t>> topLevelArgs;   // [begin, end) of each argument
        size_t argBegin = std::string::npos;
        for (size_t i = open; i < cxxSpelling.size(); ++i)
        {
            const char c = cxxSpelling[i];
            if (c == '<' || c == '(')
            {
                if (++depth == 1) argBegin = i + 1;
            }
            else if (c == '>' || c == ')')
            {
                if (--depth == 0)
                {
                    if (argBegin != std::string::npos) topLevelArgs.emplace_back(argBegin, i);
                    break;
                }
            }
            else if (c == ',' && depth == 1)
            {
                ++args;
                if (argBegin != std::string::npos) topLevelArgs.emplace_back(argBegin, i);
                argBegin = i + 1;
            }
        }
        /*
         * A mapped identity drops defaulted trailing arguments (`std.set$cplv.Key` for the full
         * `std::set<cplv::Key, std::less<..>, std::allocator<..>>`). Record the count the NAME
         * carries: the full spelling's count would make the demangler reject the name.
         */
        const std::string fullIdentity = CanonicalCxxForeignIdentity(cxxSpelling);
        if (!fullIdentity.empty() && fullIdentity != cflatName)
        {
            size_t named = 0;
            for (size_t k = 1; k < topLevelArgs.size() && named == 0; ++k)
                if (CanonicalCxxForeignIdentity(
                        cxxSpelling.substr(0, topLevelArgs[k - 1].second) + ">") == cflatName)
                    named = k;
            if (named != 0) RememberMangledArity(*this, cflatName, named);
        }
        else
            RememberMangledArity(*this, cflatName, args);

        /*
         * A NESTED template-id inside the argument list becomes its own mangled identity
         * (`std.vector<bool, std.allocator<bool>>` inside `std.__bit_reference<...>`), and the
         * hint lookup takes the LONGEST matching prefix - so without the nested count a shorter
         * hint for the same base (`std.vector$bool`, arity 1) wins and the demangler renders the
         * comma as nesting. Record every nesting level the spelling names.
         */
        for (const auto& [begin, end] : topLevelArgs)
        {
            size_t b = begin;
            size_t e = end;
            while (b < e && std::isspace((unsigned char)cxxSpelling[b])) ++b;
            while (e > b && std::isspace((unsigned char)cxxSpelling[e - 1])) --e;
            if (b >= e) continue;
            const std::string argSpelling = cxxSpelling.substr(b, e - b);
            if (argSpelling.find('<') == std::string::npos) continue;
            const std::string argName = CanonicalCxxForeignIdentity(argSpelling);
            if (argName.empty() || argName.find('$') == std::string::npos) continue;
            RememberCxxMangledArity(argName, argSpelling);
        }
}

std::string LLVMBackend::GeneratedCxxPrefixForSpelling(const std::string& cxxSpelling) const
{
        if (cxxSpelling.find("__cflat_user::") == std::string::npos) return {};
        std::vector<std::string> generatedNames;
        for (const auto& entry : generatedCxxRecords_)
        {
            const std::string& typeName = entry.first;
            const std::string cxxName =
                cflat_cinterop::GeneratedCflatStructCxxName(typeName);
            if (cxxSpelling.find(cxxName) != std::string::npos)
                generatedNames.push_back(typeName);
        }
        std::sort(generatedNames.begin(), generatedNames.end());
        std::string source;
        for (const std::string& typeName : generatedNames)
            source += generatedCxxRecords_.at(typeName).source + "\n";
        return source;
}


// The group's own headers and everything they transitively include, recorded when the group
// is bound (cold: clang's include list; warm: the cache entry's dependency list).
void LLVMBackend::RememberCxxGroupReachableFiles(size_t group,
                                                 const std::vector<std::string>& files)
{
        // No include list (a system header bound without a parse) leaves the closure unknown.
        if (group >= cxxImportGroups_.size() || files.empty()) return;
        CxxImportGroup& g = cxxImportGroups_[group];
        for (const std::string& header : g.headers)
            g.reachableFiles.insert(NormalizeCxxOwnershipPath(header));
        for (const std::string& file : files)
            g.reachableFiles.insert(NormalizeCxxOwnershipPath(file));
}

// The closure's per-file content hashes (see CxxGroupClosureHash); same files as above.
void LLVMBackend::RememberCxxGroupClosureContent(size_t group, const std::vector<CHeaderDep>& deps)
{
        if (group >= cxxImportGroups_.size()) return;
        CxxImportGroup& g = cxxImportGroups_[group];
        for (const CHeaderDep& dep : deps)
            g.closureContent[NormalizeCxxOwnershipPath(dep.path)] = dep.hash;
        g.closureHashFiles = static_cast<size_t>(-1);
        ++cxxClosureContentGeneration_;
}

/*
 * An owning-group probe compiles against its candidate's headers PLUS the groups owning the
 * template arguments, and its incremental TU keeps every header an earlier request fed in. So a
 * probe can succeed in a group that never declares the type. A candidate owns the record only
 * when the record's file is reachable from the candidate's own headers; a record reachable from
 * some other group alone is left for that group's probe. A file no group can place is accepted,
 * and so is everything when the candidate's own closure is unknown (see RememberCxxGroupReachableFiles).
 */
bool LLVMBackend::CxxDeclaringFileBelongsToOtherImportGroup(
    const std::string& declaringFile) const
{
        if (declaringFile.empty() || activeCxxRequestGroup_ == nullptr
            || activeCxxRequestGroup_->primary >= cxxImportGroups_.size())
            return false;
        const std::string normalizedFile = NormalizeCxxOwnershipPath(declaringFile);
        auto reaches = [&](const CxxImportGroup& g) {
            if (g.reachableFiles.count(normalizedFile) != 0) return true;
            for (const std::string& header : g.headers)
                if (NormalizeCxxOwnershipPath(header) == normalizedFile) return true;
            return false;
        };
        const CxxImportGroup& candidate = cxxImportGroups_[activeCxxRequestGroup_->primary];
        if (candidate.reachableFiles.empty() || reaches(candidate)) return false;
        for (size_t group : activeCxxRequestGroup_->specializationGroups)
            if (group != activeCxxRequestGroup_->primary && group < cxxImportGroups_.size()
                && reaches(cxxImportGroups_[group]))
                return false;
        for (size_t i = 0; i < cxxImportGroups_.size(); ++i)
        {
            if (i == activeCxxRequestGroup_->primary || !reaches(cxxImportGroups_[i])) continue;
            if (verbose)
                std::cout << std::format("[verbose] C++ ownership probe: '{}' is not reachable "
                                         "from '{}' ({} files), only from '{}'\n",
                                         declaringFile, activeCxxRequestGroup_->label,
                                         cxxImportGroups_[activeCxxRequestGroup_->primary]
                                             .reachableFiles.size(),
                                         cxxImportGroups_[i].headers.front());
            return true;
        }
        return false;
}

/*
 * The incremental executor keeps ONE clang TU per primary group, and a request that brings in
 * dependency headers leaves them there. A later request of that primary group then sees
 * declarations its own headers never include, and its result is cached under ITS headers only - a
 * compile that never imported the other header replays them (a `<map>` request answering
 * `cppt::Tagged<long>`, member signatures naming another header's `std::function`). Drop every
 * record, signature, function template and enum whose file no header of the request reaches in
 * the TU's include graph: what a TU of the request's own headers would not have declared.
 */
void LLVMBackend::DropCxxDeclarationsOutsideRequestGroup(const CxxRequestGroup& group,
                                                          const std::vector<CxxRequestItem>& items,
                                                          const CxxIncrementalGroup& incremental,
                                                          cflat_cinterop::ExtractResult& raw) const
{
        // A `#line` renames `file`; reachability is a property of the real file.
        auto fileOf = [](const auto& entry) -> const std::string& {
            return entry.physicalFile.empty() ? entry.file : entry.physicalFile;
        };
        std::vector<std::string> files;
        std::unordered_set<std::string> seen;
        auto collect = [&](const auto& list) {
            for (const auto& entry : list)
                if (!fileOf(entry).empty() && seen.insert(fileOf(entry)).second)
                    files.push_back(fileOf(entry));
        };
        collect(raw.records);
        collect(raw.sigs);
        collect(raw.functionTemplates);
        collect(raw.enums);
        const std::unordered_set<std::string> foreign =
            incremental.UnreachableFiles(CxxRequestIncludeRoots(group.headers), files);
        if (foreign.empty()) return;
        const std::string identity = items.size() == 1
            ? CanonicalCxxForeignIdentity(items.front().cxxSpelling) : std::string();
        auto isRequested = [&](const cflat_cinterop::RawRecord& r) {
            return r.name == items.front().cflatName || r.qualifiedName == items.front().cflatName
                || (!identity.empty() && (r.name == identity
                    || (!r.canonicalCtype.empty()
                        && CanonicalCxxForeignIdentity(r.canonicalCtype) == identity)));
        };
        // The requested type itself is foreign: answer as the group's own TU would, with nothing,
        // so the caller's cached negative fires however much else the shared TU had instantiated.
        if (items.size() == 1
            && std::any_of(raw.records.begin(), raw.records.end(), [&](const auto& r) {
                   return isRequested(r) && foreign.count(fileOf(r)) != 0;
               }))
        {
            if (verbose)
                std::cout << std::format("[verbose] C++ request in '{}': '{}' is declared only by "
                                         "headers outside its import groups\n",
                                         group.label, items.front().cxxSpelling);
            cflat_cinterop::ExtractResult none;
            none.longDoubleWidth = raw.longDoubleWidth;
            none.longDoubleIsIEEEDouble = raw.longDoubleIsIEEEDouble;
            none.targetTriple = std::move(raw.targetTriple);
            none.firstError = std::move(raw.firstError);
            raw = std::move(none);
            return;
        }
        size_t dropped = 0;
        auto drop = [&](auto& list) {
            const size_t before = list.size();
            std::erase_if(list, [&](const auto& entry) { return foreign.count(fileOf(entry)) != 0; });
            dropped += before - list.size();
        };
        drop(raw.records);
        drop(raw.sigs);
        drop(raw.functionTemplates);
        drop(raw.enums);
        if (verbose)
            std::cout << std::format("[verbose] C++ request in '{}' dropped {} declaration(s) "
                                     "from headers outside its import groups\n",
                                     group.label, dropped);
}

bool LLVMBackend::RequestCxxForeignType(const std::string& cflatName, const std::string& cxxSpelling,
                                        std::string& error, bool needDefinitions,
                                        bool explicitInstantiation, bool tentative,
                                        const std::string& extraSource,
                                        const std::string& prefixSource,
                                        bool persistOnSuccess,
                                        bool ownershipProbe,
                                        bool deferIncompleteCodegen)
{
        // Only the owner loop's own request refuses a shell; nested requests never see the flag.
        const bool rejectOpaqueResult = std::exchange(rejectOpaqueCxxTypeResults_, false);
        RememberCxxMangledArity(cflatName, cxxSpelling);
        std::string effectivePrefixSource = prefixSource.empty()
            ? GeneratedCxxPrefixForSpelling(cxxSpelling) : prefixSource;
        const bool incompleteTentative = tentative && !effectivePrefixSource.empty();
        const bool incompletePrefix = tentative && !effectivePrefixSource.empty()
            && !persistOnSuccess;
        const bool upgradingTentative = retryingTentativeCxxType_
            && cxxTentativeTypes_.count(cflatName) != 0;
        const bool uniquePtrSpelling = cxxSpelling.starts_with("std::unique_ptr<")
            || cxxSpelling.starts_with("std::vector<std::unique_ptr<");
        const bool incompleteUniquePtrTentative = incompleteTentative && uniquePtrSpelling;
        // A generated record in the spelling is still incomplete (not the upgrade after completion).
        const bool incompleteUniquePtrPrefix = incompletePrefix && uniquePtrSpelling;
        // Clang reports "no matching function for call to '__construct_at'" for vector<unique_ptr>
        // and "invalid application of 'sizeof' to an incomplete type '__cflat_user::BP'" directly.
        const auto allowsIncompleteUniquePtrDiagnostic = [&](const std::string& text) {
            const std::string first = FirstCxxErrorLine(text);
            constexpr std::string_view prefix =
                "invalid application of 'sizeof' to an incomplete type '";
            const bool incompleteSize = first.starts_with(prefix) && first.size() > prefix.size() + 1
                && first.back() == '\'';
            return incompleteUniquePtrTentative
                && (incompleteSize || first == "no matching function for call to '__construct_at'");
        };
        const bool rejectClangErrors = !effectivePrefixSource.empty()
            && cxxSpelling.find('<') != std::string::npos
            && !cxxSpelling.starts_with("std::shared_ptr<");
        // One attempt per CFlat identity per analysis; the outcome (including the diagnostic text)
        // is replayed so a second use site reports the same reason without re-parsing libc++.
        if (auto it = cxxForeignRequests_.find(cflatName); it != cxxForeignRequests_.end()
            && (!needDefinitions || cxxForeignDefinitions_.count(cflatName) != 0
                || !it->second.empty()))
        {
            error = it->second;
            return error.empty();
        }
        // "Not declared here" is a verdict on one import group: another group that includes the
        // declaring header (std::__iom_t6 lives in <iomanip>) must still get its own attempt.
        // A `decltype(ns::v<T>)` value request keeps its own verdict: `ns.v<T>` failing as a TYPE
        // first (the `ns.v<T>.f()` probe order) says nothing about the variable.
        const std::string groupScopedName = activeCxxRequestGroup_ == nullptr ? std::string()
            : cflatName + (cxxSpelling.starts_with("decltype(") ? "|V" : "")
                + "|G" + CxxIncrementalGroupKey(*activeCxxRequestGroup_);
        if (auto it = cxxForeignRequests_.find(groupScopedName);
            !groupScopedName.empty() && it != cxxForeignRequests_.end())
        {
            error = it->second;
            return false;
        }
        auto fail = [&](std::string why) {
            error = std::move(why);
            const bool groupLocal = !groupScopedName.empty()
                && error.find("does not name a C++ class type in the imported headers")
                       != std::string::npos;
            if (!tentative) cxxForeignRequests_[groupLocal ? groupScopedName : cflatName] = error;
            return false;
        };
        // A request compiles against ONE import group. Callers inside a group's extraction run
        // under that group's scope; a CFlat-spelled type resolves its group first.
        if (activeCxxRequestGroup_ == nullptr
            || (activeCxxRequestGroup_->headers.empty() && effectivePrefixSource.empty()))
            return fail(std::format("C++ type '{}' needs a C++ header in scope - "
                                    "import one with 'import cpp \"<header>\";'", cxxSpelling));
        const CxxRequestGroup& group = *activeCxxRequestGroup_;
        const std::string fileForCxxRequest = group.headers.empty()
            ? "cflat_cpp_struct.cpp" : group.headers.front();
        // The initial header walk can expose several class-template specializations under the
        // unparameterized C++ record name (clang drops specialization arguments from that name):
        // the reverse spelling map sends every one of them to that placeholder, whose layout and
        // members are the FIRST specialization's. A requested '$' specialization may alias onto
        // the placeholder only when the placeholder's own recorded spelling is that same
        // specialization (`std.vector` = std::vector<at::Tensor>, so signatures returning it and
        // a `std.vector<at.Tensor>` local name one class); any other specialization keeps its own.
        auto stripRecordTag = [](const std::string& spelling) { return StripCxxRecordTag(spelling); };
        auto isUnparameterizedTemplateHit = [&](const std::string& knownName,
                                                const std::string& canonical) {
            const size_t separator = cflatName.find('$');
            if (separator == std::string::npos || knownName != cflatName.substr(0, separator))
                return false;
            auto own = cxxCflatToCxxSpelling_.find(knownName);
            return own == cxxCflatToCxxSpelling_.end()
                || stripRecordTag(own->second) != stripRecordTag(canonical);
        };

        /*
         * A request parses the whole C++ TU TWICE (stage 1 without CodeGen, stage 2 with), which for
         * a libc++ specialization is the most expensive thing this compiler does. The result is a
         * pure function of the import group's headers, its defines, the instantiation spelling and
         * the emit mode, so it is cached process-wide next to the header bindings: a second file in
         * the same invocation, and every LSP reanalysis of the same file, replay it instead.
         * Cleared by nothing that ResetForReanalysis touches - the cache is static and validated by
         * header mtime/content hash, like the header cache.
         */
        CxxRequestItem item;
        item.cflatName = cflatName;
        item.cxxSpelling = cxxSpelling;
        item.needDefinitions = needDefinitions;
        item.explicitInstantiation = explicitInstantiation;
        // Instantiate members to check incomplete arguments when required. Base requests defer
        // this until their derived [cpp] struct is complete.
        item.instantiateMembers = !cxxSpelling.empty() && cxxSpelling == cxxIncompleteArgumentSpelling_
            && !uniquePtrSpelling && !deferIncompleteCodegen;
        const bool incrementalRequests = UseCxxIncrementalRequests();
        const bool incrementalSpellingSafe = CxxIncrementalSpellingSafe(cxxSpelling);
        const std::vector<CxxRequestItem> single{ item };
        const std::vector<std::string> requestArgs = BuildCxxRequestClangArgs(group);
        const std::string probeSource = BuildCxxRequestIncludes(group) + effectivePrefixSource
            + BuildCxxRequestMarkers(single, /*instantiateAll*/ true);
        const std::string probeKey =
            CxxTypeRequestCacheKey(group, item, probeSource, requestArgs, /*emitDefinitions*/ false);
        std::string requestKey = probeKey;
        /*
         * A probe clang rejects (a namespace asked for as a class, a spelling that does not
         * compile) is as deterministic as a success, so its reason is cached too; a warm compile
         * then answers it without parsing the header.
         */
        const std::string negativeKey = probeKey + "|NEG"
            + CxxFailureGroupsContentKey()
            + CxxRequestGroupsContentKey(group, "TCG", cxxSpelling)
            + CxxRejectedOwnerProbesKey(group);
        // Only an owner probe is refused for its declaring group: a plain request for the type binds it.
        const std::string ownerRefusalKey = negativeKey + "|OWNER";
        const std::string scalarKey = probeKey + "|TYPEDEF";
        auto bindScalarTypedef = [&](const std::string& spelling) {
            TypeAndValue mapped;
            if (!MapCTypeToTypeAndValue(spelling, mapped, /*cxxBoundary*/ true)
                || mapped.TypeName.empty() || (mapped.IsFunctionPointer && mapped.Pointer))
                return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                        cxxSpelling));
            // A class pointee this request has not published yet (Later<T>* in Box<T>) maps to an
            // opaque void*: request it by name, as a signature would, then map again.
            cflat_cinterop::RawSig pointeeSig;
            pointeeSig.isCxx = true;
            pointeeSig.retType = spelling;
            if (mapped.TypeName == "void" && mapped.Pointer && RequestCxxSignatureTypes(pointeeSig))
            {
                TypeAndValue published;
                if (MapCTypeToTypeAndValue(spelling, published, /*cxxBoundary*/ true)
                    && !published.TypeName.empty())
                    mapped = published;
            }
            // A pointee that is still unpublished is never bound as void*: the typedef is refused.
            {
                std::string pointee = spelling.substr(0, spelling.find_first_of("*&"));
                while (!pointee.empty() && pointee.back() == ' ') pointee.pop_back();
                const bool specializedPointee = pointee.find('<') != std::string::npos;
                if (mapped.TypeName == "void" && mapped.Pointer && specializedPointee)
                    return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                            cxxSpelling));
            }
            // A function-pointer typedef (std::new_handler) binds like `using F = function<...>`.
            if (mapped.IsFunctionPointer)
            {
                functionTypeAliases[cflatName] = mapped;
                cxxForeignRequests_[cflatName] = "";
                return true;
            }
            std::string spelled = mapped.TypeName;
            if (mapped.Pointer) spelled += "*";
            if (mapped.ValuePointerDepth() >= 3) spelled.append(mapped.ValuePointerDepth() - 1, '*');
            else if (mapped.ElemPointer) spelled += "*";
            typeAliases[cflatName] = spelled;
            NoteTypeAliasKey(cflatName);
            const uint32_t pointeeConstMask = mapped.PointeeConstMask();
            if (pointeeConstMask != 0)
                typeAliasConstMasks[cflatName] = pointeeConstMask;
            if (mapped.IsCxxNullptrT) cxxNullptrTAliases_.insert(cflatName);
            cxxForeignRequests_[cflatName] = "";
            return true;
        };
        /*
         * The spelling names an enum (std::byte, std::endian). entries[0] is the type head, the
         * rest its enumerators as "<marker>.<name>"; both are renamed onto cflatName, so an inline
         * namespace (std::__1) never leaks into the CFlat spelling. Unscoped enumerators are also
         * injected into the enclosing scope, as C++ does.
         */
        const std::string enumKey = probeKey + "|ENUM";
        auto bindRequestEnum = [&](const std::vector<CEnumEntry>& entries) {
            if (entries.empty())
                return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                        cxxSpelling));
            const CEnumEntry& head = entries.front();
            TypeAndValue backing;
            if (head.underlyingType.empty()
                || !MapCTypeToTypeAndValue(head.underlyingType, backing, /*cxxBoundary*/ true))
                return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                        cxxSpelling));
            if (head.isScoped) RegisterScopedEnumType(cflatName);
            importedEnumTypes_.insert(cflatName);
            RegisterEnumBackingType(cflatName, backing.TypeName);
            if (TypeAndValue promoted; !head.promotedType.empty()
                && MapCTypeToTypeAndValue(head.promotedType, promoted, /*cxxBoundary*/ true))
                enumPromotedTypes_[cflatName] = promoted.TypeName;
            for (size_t pos = 0; (pos = cflatName.find('.', pos)) != std::string::npos; ++pos)
                RegisterNamespace(cflatName.substr(0, pos));
            const size_t lastDot = cflatName.rfind('.');
            const std::string parent = lastDot == std::string::npos
                ? std::string{} : cflatName.substr(0, lastDot);
            std::vector<CEnumEntry> constants;
            for (size_t i = 1; i < entries.size(); ++i)
            {
                const size_t dot = entries[i].name.rfind('.');
                if (dot == std::string::npos) continue;
                const std::string bare = entries[i].name.substr(dot + 1);
                CEnumEntry e = entries[i];
                e.enumType = cflatName;
                e.name = cflatName + "." + bare;
                // Demand for an unnamed-namespace enum rebinds the extracted spelling: same entity.
                if (auto anon = cxxAnonEnumeratorFiles_.find(e.name);
                    anon != cxxAnonEnumeratorFiles_.end() && cxxAnonymousNamespaceClassNames_.count(cflatName))
                    e.anonNamespaceFile = anon->second;
                constants.push_back(e);
                e.anonNamespaceFile.clear();
                if (!head.isScoped)
                {
                    e.name = parent.empty() ? bare : parent + "." + bare;
                    constants.push_back(std::move(e));
                }
            }
            RegisterCEnums(constants, group.headers.empty() ? cflatName : group.headers.front(),
                           /*cxxBoundary*/ true);
            cxxForeignRequests_[cflatName] = "";
            return true;
        };
        {
            CFileSigCacheEntry positive;
            std::string positiveMiss;
            if (TryLoadCxxTypeRequestCache(group, scalarKey, /*emitDefinitions*/ false, positive,
                                           positiveMiss, /*allowDisk*/ true)
                && positive.macros.size() == 1 && positive.macros.front().name == kScalarCxxRequestMarker)
                return bindScalarTypedef(positive.macros.front().file);
        }
        {
            CFileSigCacheEntry positive;
            std::string positiveMiss;
            if (TryLoadCxxTypeRequestCache(group, enumKey, /*emitDefinitions*/ false, positive,
                                           positiveMiss, /*allowDisk*/ true)
                && !positive.enums.empty())
                return bindRequestEnum(positive.enums);
        }
        // A `decltype(ns::v)` spelling (TryBindCxxNamespaceConstant): the folded value, bound as
        // a constexpr global under cflatName.
        const std::string constKey = probeKey + "|CONST";
        // A class-typed constant binds its class first; header-owned storage (isCxxConstexpr
        // without a folded value) comes with the companion bitcode its definitions stage emitted.
        auto bindRequestClass = [&](const std::string& classSpelling) {
            cflat_cinterop::RawSig sig;
            sig.isCxx = true;
            sig.retType = classSpelling;
            return RequestCxxSignatureTypes(sig);
        };
        auto classConstantSpelling = [&](const CFileSigCacheEntry& entry) {
            for (const auto& m : entry.macros)
                if (m.name == kClassConstantCxxRequestMarker) return m.file;
            return std::string();
        };
        auto bindRequestConstant = [&](CGlobalEntry g, const std::string& classSpelling = {},
                                       const std::string& bitcode = {}) {
            if (!classSpelling.empty())
            {
                if (!bindRequestClass(classSpelling))
                    return fail(std::format("'{}' has no bindable C++ class type '{}'",
                                            cxxSpelling, classSpelling));
                // The stored CFlat type name is the writer's (its history may have named the
                // class differently); re-resolve the spelling here, as a live request does.
                cflat_cinterop::RawGlobalVar classVar;
                classVar.ctype = classSpelling;
                classVar.isCxxClassObject = true;
                classVar.isConst = g.isConst;   // the spelling is unqualified
                CGlobalEntry resolved;
                if (!MapRawGlobal(classVar, resolved, /*cxxBoundary*/ true)
                    || !resolved.bindRefusal.empty())
                    return fail(std::format("'{}' has no bindable C++ class type '{}'",
                                            cxxSpelling, classSpelling));
                g.type = resolved.type;
            }
            if (!bitcode.empty() && symbolSink_ == nullptr) AdoptCxxCompanionBitcode(bitcode);
            g.name = cflatName;
            g.qualifiedName = cflatName;
            g.type.VariableName = cflatName;
            RegisterCGlobals({ g }, group.headers.empty() ? cflatName : group.headers.front());
            cxxForeignRequests_[cflatName] = "";
            // CXXCALL: a dynamic thread_local is read through a generated accessor, whose body clang
            // lowers through the TLS wrapper (lazy per-thread initialization).
            if (g.isThreadLocal && symbolSink_ == nullptr)
                if (auto* global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
                        GlobalVariableStorage(cflatName));
                    global != nullptr && !cxxThreadLocalAccessors_.contains(global->getName().str()))
                {
                    const std::string accessor = std::format("__cflat_tls_{:016x}",
                        HashWrapperKey(group.headers.empty() ? cxxSpelling : group.headers.front() + "|" + cxxSpelling));
                    // The request spells the object as `decltype(ns::v)`.
                    std::string object = cxxSpelling;
                    if (object.starts_with("decltype(") && object.ends_with(")"))
                        object = object.substr(9, object.size() - 10);
                    const std::string source = "extern \"C\" __attribute__((weak)) void* " + accessor
                        + "() { return (void*)__builtin_addressof(" + object + "); }\n";
                    CSigEntry accessorSig;
                    std::string accessorError;
                    if (RequestGeneratedCxxWrapper(group, source, accessor, "TLS", accessorSig, accessorError))
                    {
                        cxxThreadLocalAccessors_[global->getName().str()] = accessor;
                        cxxThreadLocalNames_[global->getName().str()] = cflatName;
                    }
                }
            return GlobalVariableStorage(cflatName) != nullptr
                || fail(std::format("'{}' is not a constant of a supported type", cxxSpelling));
        };
        /*
         * An unscoped enumerator through its parent scope (std.regex_constants.format_first_only,
         * std.ios_base.beg): bind its enum type, whose registration publishes the parent-scope
         * name; a path that registration does not cover gets the enumerator under cflatName.
         */
        auto bindRequestEnumerator = [&](const std::string& enumSpelling, long long value) {
            std::string spelled = enumSpelling;
            if (spelled.starts_with("enum ")) spelled.erase(0, 5);
            // Clang spells an unnamed-namespace enum "(anonymous namespace)::E": not C++ text, so drop it.
            for (const std::string anon = "(anonymous namespace)::"; ;)
            {
                const size_t at = spelled.find(anon);
                if (at == std::string::npos) break;
                spelled.erase(at, anon.size());
            }
            const std::string identity = CanonicalCxxForeignIdentity(spelled);
            if (identity.empty())
                return fail(std::format("'{}' has no bindable C++ enum type '{}'", cxxSpelling, spelled));
            if (ResolveEnumTypeName(identity).empty() && GetEnumBackingType(identity).empty())
            {
                std::string enumError;
                RequestCxxForeignType(identity, spelled, enumError);
            }
            if (GetEnumBackingType(identity).empty())
                return fail(std::format("'{}' has no bindable C++ enum type '{}'", cxxSpelling, spelled));
            if (GlobalVariableStorage(cflatName) == nullptr)
            {
                CEnumEntry e;
                e.name = cflatName;
                e.enumType = identity;
                e.value = value;
                RegisterCEnums({ e }, group.headers.empty() ? cflatName : group.headers.front(),
                               /*cxxBoundary*/ true);
            }
            cxxForeignRequests_[cflatName] = "";
            return GlobalVariableStorage(cflatName) != nullptr
                || fail(std::format("'{}' is not a constant of a supported type", cxxSpelling));
        };
        {
            CFileSigCacheEntry positive;
            std::string positiveMiss;
            if (TryLoadCxxTypeRequestCache(group, constKey, /*emitDefinitions*/ false, positive,
                                           positiveMiss, /*allowDisk*/ true))
            {
                if (positive.macros.size() == 1 && positive.enums.size() == 1
                    && positive.macros.front().name == kEnumeratorCxxRequestMarker)
                    return bindRequestEnumerator(positive.macros.front().file,
                                                 positive.enums.front().value);
                if (positive.globals.size() == 1)
                    return bindRequestConstant(positive.globals.front(),
                                               classConstantSpelling(positive), positive.cxxBitcode);
            }
        }
        {
            CFileSigCacheEntry negative;
            std::string negativeMiss;
            if ((TryLoadCxxTypeRequestCache(group, negativeKey, /*emitDefinitions*/ false, negative,
                                            negativeMiss, /*allowDisk*/ true)
                 || (ownershipProbe
                     && TryLoadCxxTypeRequestCache(group, ownerRefusalKey, /*emitDefinitions*/ false,
                                                   negative, negativeMiss, /*allowDisk*/ true)))
                && negative.macros.size() == 1 && negative.macros.front().name == kNegativeCxxRequestMarker)
            {
                if (negative.macros.front().file == kCxxAllDefaultTemplateRetry)
                {
                    rejectOpaqueCxxTypeResults_ = rejectOpaqueResult;
                    return RequestCxxForeignType(cflatName, cxxSpelling + "<>", error,
                                                 needDefinitions, explicitInstantiation, tentative,
                                                 extraSource, prefixSource, persistOnSuccess,
                                                 ownershipProbe);
                }
                // A served refused owner probe whose cold chunk left TU state is replayed into this
                // group's live TU before its next live request (DrainServedOwnerProbes); a stateless one is not.
                if (ownershipProbe && incrementalRequests && incrementalSpellingSafe
                    && negative.macros.front().value != kNegativeCxxRequestLeftNoState
                    && !cxxDemandLiveKeys_.contains(negativeKey)
                    && servedOwnerProbeKeys_.insert(negativeKey).second)
                    pendingServedOwnerProbes_.push_back(
                        { CxxIncrementalGroupKey(group), group, item, effectivePrefixSource });
                return fail(negative.macros.front().file);
            }
        }
        // Stage 1's verdict on the live TU, read before any later request overwrites it.
        bool stage1LeftState = true;
        auto failDeterministic = [&](std::string why) {
            CFileSigCacheEntry negative;
            CMacroEntry marker;
            marker.name = kNegativeCxxRequestMarker;
            marker.file = why;
            if (!stage1LeftState) marker.value = kNegativeCxxRequestLeftNoState;
            if (verbose && ownershipProbe)
                std::cout << std::format("[verbose] C++ owner probe '{}' refused, {} TU state\n",
                                         cxxSpelling, stage1LeftState ? "left" : "left no");
            negative.macros.push_back(std::move(marker));
            StoreCxxTypeRequestCache(group, why == kCxxOwnershipProbeRejected ? ownerRefusalKey : negativeKey,
                                     /*emitDefinitions*/ false, std::move(negative), /*allowDisk*/ true,
                                     nullptr);
            return fail(std::move(why));
        };

        std::vector<CRecordEntry> records;
        std::vector<CSigEntry> requestSigs;
        // Free operator TEMPLATES over the requested specialization, harvested by the same walk
        // that collects its concrete free operators. Cached with the signatures.
        std::vector<cflat_cinterop::RawFunctionTemplate> requestTemplates;
        std::string requestBitcode;
        cflat_cinterop::ExtractResult probe;
        bool cached = false;
        bool finalCached = false;
        {
            CFileSigCacheEntry cachedEntry;
            std::string missReason;
            if (TryLoadCxxTypeRequestCache(group, probeKey, /*emitDefinitions*/ false,
                                           cachedEntry, missReason,
                                           /*allowDisk*/ true)
                && !cachedEntry.records.empty())
            {
                records = cachedEntry.records;
                requestSigs = cachedEntry.sigs;
                requestTemplates = cachedEntry.functionTemplates;
                requestBitcode = cachedEntry.cxxBitcode;
                probe.functionTemplates = requestTemplates;
                SetCInteropTargetFacts(cachedEntry.longDoubleWidth,
                                       cachedEntry.longDoubleIsIEEEDouble,
                                       cachedEntry.targetTriple);
                for (const CRecordEntry& record : records)
                    probe.records.push_back(RawRecordFromCxxCache(record));
                cached = true;
            }
        }

        const bool generatedRequest = IsCppStructName(cflatName);
        auto findRequestedRecord = [&](const std::vector<cflat_cinterop::RawRecord>& list)
            -> const cflat_cinterop::RawRecord* {
            // A same-named import carries the [cpp] struct's bare name too; clang spells it apart.
            for (const auto& r : list)
                if ((r.name == cflatName || r.qualifiedName == cflatName)
                    && (!generatedRequest || r.canonicalCtype.find("__cflat_user::") != std::string::npos))
                    return &r;
            const std::string requestedIdentity =
                CanonicalCxxForeignIdentity(cxxSpelling);
            for (const auto& r : list)
                if ((!requestedIdentity.empty() && r.name == requestedIdentity)
                    || (!r.canonicalCtype.empty()
                        && CanonicalCxxForeignIdentity(r.canonicalCtype)
                           == requestedIdentity))
                    return &r;
            return nullptr;
        };
        auto findRegisteredRecord = [&](const std::vector<CRecordEntry>& list)
            -> const CRecordEntry* {
            // A same-named import carries the [cpp] struct's bare name too; clang spells it apart.
            for (const auto& r : list)
                if ((r.name == cflatName || r.qualifiedName == cflatName)
                    && (!generatedRequest || r.canonicalCtype.find("__cflat_user::") != std::string::npos))
                    return &r;
            const std::string requestedIdentity =
                CanonicalCxxForeignIdentity(cxxSpelling);
            for (const auto& r : list)
                if ((!requestedIdentity.empty() && r.name == requestedIdentity)
                    || (!r.canonicalCtype.empty()
                        && CanonicalCxxForeignIdentity(r.canonicalCtype)
                           == requestedIdentity))
                    return &r;
            return nullptr;
        };
        auto publishRequestSpelling = [&](const std::string& canonical) {
            auto known = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(canonical));
            const std::string mappedName = known == cxxForeignTypeSpellings_.end()
                || isUnparameterizedTemplateHit(known->second, canonical)
                ? cflatName : known->second;
            if (!canonical.empty())
                cxxForeignTypeSpellings_[SqueezeCxxSpelling(canonical)] = mappedName;
            cxxForeignTypeSpellings_[SqueezeCxxSpelling(cxxSpelling)] = mappedName;
            cxxCflatToCxxSpelling_[cflatName] = cxxSpelling;
        };

        // Counted per spelling in the trace, cache-hit replays included, so request counts stay
        // comparable across runs; a replay is marked so the two are told apart.
        llvm::TimeTraceScope scope("CxxTypeRequest",
                                   cached ? cxxSpelling + " (cache)" : cxxSpelling);

        if (!cached || needDefinitions)
        {
            if (!cached)
            {
                // Stage 1: the member list and their canonical signatures. No CodeGen.
                {
                    llvm::TimeTraceScope stage1("CxxRequestStage1", cxxSpelling);
                    if (!RunCxxTypeRequests(group, single, /*extraSource*/ {},
                                            /*emitDefinitions*/ false, probe, error,
                                            effectivePrefixSource))
                        return fail(std::format("C++ type '{}' could not be parsed: {}",
                                                cxxSpelling, error));
                    stage1LeftState = lastCxxTypeRequestLeftState_;
                    if (!probe.invalidCxxTypeRequestError.empty())
                    {
                        if (probe.invalidCxxTypeRequestError.find(
                                cflat_cinterop::kCxxNotConstantVariableRefusal) != std::string::npos)
                            cxxNotConstantVariables_.insert(cflatName);
                        return fail(probe.invalidCxxTypeRequestError);
                    }
                }
                const bool generatedRequestMissing = generatedCxxRecords_.count(cflatName) != 0
                    && probe.records.empty();
                if (rejectClangErrors && !probe.firstError.empty()
                    && !allowsIncompleteUniquePtrDiagnostic(probe.firstError)
                    && !generatedRequestMissing)
                    return failDeterministic(std::format("C++ type '{}' could not be parsed: {}",
                                            cxxSpelling, FirstCxxErrorLine(probe.firstError)));
                // A one-shot request can harvest owner records with a requested scalar member
                // typedef. Bind the marker before the record-only class request path.
                if (!incrementalRequests && cxxSpelling.find(">::") != std::string::npos)
                    for (const auto& t : probe.typedefs)
                        if (t.name == "__cflat_req_0" && !t.underlying.empty())
                            return bindScalarTypedef(t.underlying);
                if (probe.records.empty())
                {
                    if (generatedRequestMissing && !probe.firstError.empty())
                        return fail("clang: " + FirstCxxErrorLine(probe.firstError));
                    std::vector<CEnumEntry> requestEnums;
                    for (const auto& re : probe.enums)
                    {
                        const size_t markerAt = re.name.find("req_0");
                        if (markerAt == std::string::npos
                            || (markerAt + 5 != re.name.size() && re.name[markerAt + 5] != '.'))
                            continue;
                        CEnumEntry e;
                        e.name = re.name; e.enumType = re.enumType;
                        e.underlyingType = re.underlyingType; e.promotedType = re.promotedType;
                        e.isScoped = re.isScoped; e.value = re.value;
                        e.line = re.line ? re.line : 1; e.col = re.col < 0 ? 0 : re.col;
                        // The head (no '.' after the marker) leads the list.
                        if (markerAt + 5 == re.name.size())
                            requestEnums.insert(requestEnums.begin(), std::move(e));
                        else
                            requestEnums.push_back(std::move(e));
                    }
                    for (const auto& rg : probe.globals)
                    {
                        CGlobalEntry g;
                        if (!rg.name.ends_with("req_0")) continue;
                        if (rg.isEnumerator)
                        {
                            CFileSigCacheEntry positive;
                            CMacroEntry marker;
                            marker.name = kEnumeratorCxxRequestMarker;
                            marker.file = rg.ctype;
                            positive.macros.push_back(std::move(marker));
                            CEnumEntry e;
                            e.name = cflatName;
                            e.value = rg.constantValue;
                            positive.enums.push_back(std::move(e));
                            StoreCxxTypeRequestCache(group, constKey, /*emitDefinitions*/ false,
                                                     std::move(positive), /*allowDisk*/ true, nullptr);
                            return bindRequestEnumerator(rg.ctype, rg.constantValue);
                        }
                        const bool hasObjectStorage = !rg.isCompileTimeConstant
                            && !rg.linkageName.empty();
                        // A class-typed object needs its record registered before its global;
                        // scalar variable-template storage uses the same request result directly.
                        const bool classConstant = hasObjectStorage && rg.isCxxClassObject;
                        if (classConstant && !bindRequestClass(rg.ctype))
                            return fail(std::format("'{}' has no bindable C++ class type '{}'",
                                                    cxxSpelling, rg.ctype));
                        if (!MapRawGlobal(rg, g, /*cxxBoundary*/ true)) continue;
                        if (!g.bindRefusal.empty()) return fail(g.bindRefusal);
                        CFileSigCacheEntry positive;
                        bool withDefinitions = false;
                        if (classConstant)
                        {
                            CMacroEntry marker;
                            marker.name = kClassConstantCxxRequestMarker;
                            marker.file = rg.ctype;
                            positive.macros.push_back(std::move(marker));
                        }
                        // Header-owned storage (inline / constexpr): the definitions stage of
                        // this same request emits it, so a use links to the one real object.
                        if (hasObjectStorage && rg.isCxxConstexpr)
                        {
                            llvm::TimeTraceScope stage2("CxxRequestStage2", cxxSpelling);
                            cflat_cinterop::ExtractResult emitted;
                            std::string err2;
                            if (!RunCxxTypeRequests(group, single, /*extraSource*/ {},
                                                    /*emitDefinitions*/ true, emitted, err2,
                                                    effectivePrefixSource))
                                return fail(std::format("C++ variable '{}' could not be emitted: {}",
                                                        cxxSpelling, FirstCxxErrorLine(err2)));
                            SetCInteropTargetFacts(emitted);
                            positive.longDoubleWidth = emitted.longDoubleWidth;
                            positive.longDoubleIsIEEEDouble = emitted.longDoubleIsIEEEDouble;
                            positive.targetTriple = emitted.targetTriple;
                            positive.cxxBitcode = emitted.bitcode;
                            if (emitted.demandRecorded)
                            {
                                positive.cxxDemandGroupKey = CxxIncrementalGroupKey(group);
                                positive.cxxDemandReplayChunk = emitted.demandReplayChunk;
                            }
                            withDefinitions = true;
                        }
                        const std::string bitcode = positive.cxxBitcode;
                        positive.globals.push_back(g);
                        StoreCxxTypeRequestCache(group, constKey, withDefinitions,
                                                 std::move(positive), /*allowDisk*/ true, nullptr);
                        return bindRequestConstant(std::move(g), classConstant ? rg.ctype : "",
                                                   bitcode);
                    }
                    if (!requestEnums.empty() && requestEnums.front().name.ends_with("req_0"))
                    {
                        CFileSigCacheEntry positive;
                        positive.enums = requestEnums;
                        StoreCxxTypeRequestCache(group, enumKey, /*emitDefinitions*/ false,
                                                 std::move(positive), /*allowDisk*/ true, nullptr);
                        return bindRequestEnum(requestEnums);
                    }
                    // The spelling names a typedef of a builtin (::uint32_t): an alias, cached as one.
                    for (const auto& t : probe.typedefs)
                        if (t.name.ends_with("req_0") && !t.underlying.empty())
                        {
                            CFileSigCacheEntry positive;
                            CMacroEntry marker;
                            marker.name = kScalarCxxRequestMarker;
                            marker.file = t.underlying;
                            positive.macros.push_back(std::move(marker));
                            StoreCxxTypeRequestCache(group, scalarKey, /*emitDefinitions*/ false,
                                                     std::move(positive), /*allowDisk*/ true, nullptr);
                            return bindScalarTypedef(t.underlying);
                        }
                    /*
                     * A bare class-template name (`std.barrier`) whose every parameter has a
                     * default names the `<>` specialization, as in C++. Cached as a redirect so
                     * a warm compile goes straight to the `<>` request.
                     */
                    if (!cxxSpelling.ends_with(">")
                        && FirstCxxErrorLine(probe.firstError).find("requires template arguments")
                            != std::string::npos)
                    {
                        CFileSigCacheEntry redirect;
                        CMacroEntry marker;
                        marker.name = kNegativeCxxRequestMarker;
                        marker.file = kCxxAllDefaultTemplateRetry;
                        redirect.macros.push_back(std::move(marker));
                        StoreCxxTypeRequestCache(group, negativeKey, /*emitDefinitions*/ false,
                                                 std::move(redirect), /*allowDisk*/ true, nullptr);
                        rejectOpaqueCxxTypeResults_ = rejectOpaqueResult;
                        return RequestCxxForeignType(cflatName, cxxSpelling + "<>", error,
                                                     needDefinitions, explicitInstantiation,
                                                     tentative, extraSource, prefixSource,
                                                     persistOnSuccess, ownershipProbe);
                    }
                    return failDeterministic(std::format(
                        "'{}' does not name a C++ class type in the imported headers", cxxSpelling));
                }
            }
            const auto* probeTarget = findRequestedRecord(probe.records);
            if (probeTarget == nullptr)
                return fail(std::format("C++ type '{}' was not present in its request result",
                                        cxxSpelling));
            // Decided per analysis from the import set. The probe result is cached in memory and the
            // refusal on disk under ownerRefusalKey, so neither re-parses this group.
            const bool ownershipRejected = ownershipProbe
                && CxxDeclaringFileBelongsToOtherImportGroup(probeTarget->file);

            // The member-signature types exposed by this class are known before its stage 2.
            // Batch the owner and those nested requests so one frontend supplies all ODR-uses.
            std::vector<CRecordEntry> probeRecords;
            MapRawRecords(probe, probeRecords);
            if (!cached)
            {
                CFileSigCacheEntry entry;
                entry.longDoubleWidth = probe.longDoubleWidth;
                entry.longDoubleIsIEEEDouble = probe.longDoubleIsIEEEDouble;
                entry.targetTriple = probe.targetTriple;
                entry.records = probeRecords;
                entry.functionTemplates = probe.functionTemplates;
                requestTemplates = probe.functionTemplates;
                for (const auto& rawSig : probe.sigs)
                {
                    CSigEntry sig;
                    if (MapRawSig(rawSig, sig)) entry.sigs.push_back(std::move(sig));
                }
                if (!probeRecords.empty())
                    StoreCxxTypeRequestCache(group, probeKey, /*emitDefinitions*/ false,
                                             std::move(entry),
                                             /*allowDisk*/ !ownershipRejected
                                                 && (!rejectClangErrors || probe.firstError.empty())
                                                 && !probe.records.empty(),
                                             /*allowDiskReason*/
                                             ownershipRejected ? "ownership probe rejected"
                                             : rejectClangErrors && !probe.firstError.empty()
                                                 ? "rejected clang error" : nullptr);
            }
            // The verdict depends on the import set, which the key covers: served warm like any refusal.
            if (ownershipRejected)
                return cached ? fail(kCxxOwnershipProbeRejected)
                              : failDeterministic(kCxxOwnershipProbeRejected);

            cflat_cinterop::ExtractResult raw;
            if (needDefinitions)
            {
            /*
             * Stage 2: same TU, plus an ODR-USE per member, with CodeGen. Stage 1 alone reports
             * member TEMPLATES only as uninstantiated patterns (no linkage name), so the member
             * surface it sees is SMALLER - `std::string("literal")` would be missing. LSP analysis
             * therefore runs this stage too and only throws the module away, so the editor's
             * diagnostics match the compiler's.
             */
            {
                std::string freeTemplateUses;
                const size_t templateEnd = cxxSpelling.find('<');
                const std::string requestedBase = templateEnd == std::string::npos
                    ? cxxSpelling : cxxSpelling.substr(0, templateEnd);
                const size_t namespaceEnd = requestedBase.rfind("::");
                const std::string requestedShort = namespaceEnd == std::string::npos
                    ? requestedBase : requestedBase.substr(namespaceEnd + 2);
                const std::string requestedNamespace = namespaceEnd == std::string::npos
                    ? std::string() : requestedBase.substr(0, namespaceEnd);
                for (const auto& functionTemplate : probe.functionTemplates)
                {
                    if (requestedBase.starts_with("std::")) continue;
                    if (functionTemplate.kind != cflat_cinterop::RawFunctionTemplate::Free
                        || functionTemplate.cxxSpelling.find("operator<=>") == std::string::npos
                        || (!requestedNamespace.empty()
                            && functionTemplate.cxxSpelling.find(requestedNamespace)
                                   == std::string::npos))
                        continue;
                    const bool mentionsRequestedType = std::any_of(
                        functionTemplate.parameterTypes.begin(),
                        functionTemplate.parameterTypes.end(), [&](const std::string& parameter) {
                            return parameter.find(requestedShort) != std::string::npos;
                        });
                    if (!mentionsRequestedType) continue;
                    freeTemplateUses += "__attribute__((used, noinline)) static void "
                        "__cflat_use_free_cmp___cflat_req_0(" + cxxSpelling
                        + "* a, " + cxxSpelling + "* b) { (void)(*a <=> *b); }\n";
                }
                const std::string stage2Extra =
                    CxxRequestOdrUsePreamble()
                    + BuildCxxRequestOdrUses(*probeTarget, "__cflat_req_0", "",
                                             incrementalRequests && incrementalSpellingSafe)
                    + BuildCxxRequestInheritedOdrUses(probe.records, *probeTarget,
                                                      "__cflat_req_0", "",
                                                      incrementalRequests && incrementalSpellingSafe)
                    + BuildStdFunctionCtorUse(cxxSpelling, "__cflat_req_0")
                    + BuildCxxVirtualThunks(probe.records)
                    + freeTemplateUses;
                const std::string stage2CacheExtra =
                    CxxRequestOdrUsePreamble()
                    + BuildCxxRequestOdrUses(*probeTarget, "__cflat_req_0", "", false)
                    + BuildCxxRequestInheritedOdrUses(probe.records, *probeTarget,
                                                      "__cflat_req_0", "", false)
                    + BuildStdFunctionCtorUse(cxxSpelling, "__cflat_req_0")
                    + BuildCxxVirtualThunks(probe.records)
                    + freeTemplateUses;
                const std::string stage2CacheSource =
                    BuildCxxRequestIncludes(group) + effectivePrefixSource
                    + BuildCxxRequestMarkers(single, /*instantiateAll*/ false)
                    + stage2CacheExtra;
                requestKey =
                    CxxTypeRequestCacheKey(group, item, stage2CacheSource, requestArgs,
                                           /*emitDefinitions*/ true);
                if (verbose)
                    llvm::errs() << std::format(
                        "[verbose] C++ type request stage-2 key for {}: {}\n",
                        cxxSpelling, requestKey);
                CFileSigCacheEntry cachedEntry;
                std::string missReason;
                /*
                 * A tentative unique_ptr over a not-yet-complete CFlat record cannot instantiate
                 * its deleter, so stage 2 can only fail. Worse, in an incremental group the failed
                 * default_delete::operator() survives the rollback as an invalid instantiation, and
                 * the upgrade after completion never emits its body. Keep the stage-1 surface.
                 */
                if (incompleteUniquePtrPrefix || deferIncompleteCodegen)
                    raw = probe;
                else if (TryLoadCxxTypeRequestCache(group, requestKey, /*emitDefinitions*/ true,
                                                    cachedEntry, missReason,
                                                    /*allowDisk*/ true))
                {
                    records = std::move(cachedEntry.records);
                    requestSigs = std::move(cachedEntry.sigs);
                    requestTemplates = std::move(cachedEntry.functionTemplates);
                    requestBitcode = std::move(cachedEntry.cxxBitcode);
                    SetCInteropTargetFacts(cachedEntry.longDoubleWidth,
                                           cachedEntry.longDoubleIsIEEEDouble,
                                           cachedEntry.targetTriple);
                    finalCached = true;
                }
                if (!finalCached && !incompleteUniquePtrPrefix && !deferIncompleteCodegen)
                {
                records.clear();
                requestSigs.clear();
                requestBitcode.clear();
                llvm::TimeTraceScope stage2("CxxRequestStage2", cxxSpelling);
                std::string err2;
                cflat_cinterop::ExtractResult emitted;
                const bool emittedOk = RunCxxTypeRequests(group, single,
                                      stage2Extra,
                                      /*emitDefinitions*/ true, emitted, err2,
                                      effectivePrefixSource);
                if (!emittedOk && incrementalRequests && incrementalSpellingSafe)
                    return fail(std::format("C++ type '{}' could not be parsed: {}",
                                            cxxSpelling, FirstCxxErrorLine(err2)));
                if (emittedOk && !emitted.invalidCxxTypeRequestError.empty())
                    return fail(emitted.invalidCxxTypeRequestError);
                if (emittedOk && !emitted.records.empty())
                    raw = std::move(emitted);
                }
            }
            }
            else
                raw = std::move(probe);
            const bool generatedRequestMissing = !finalCached
                && generatedCxxRecords_.count(cflatName) != 0 && raw.records.empty();
            if (!finalCached && rejectClangErrors && !raw.firstError.empty()
                && !allowsIncompleteUniquePtrDiagnostic(raw.firstError)
                && !generatedRequestMissing)
                return fail(std::format("C++ type '{}' could not be parsed: {}",
                                        cxxSpelling, FirstCxxErrorLine(raw.firstError)));
            if (!finalCached && raw.records.empty())
            {
                if (generatedCxxRecords_.count(cflatName) != 0 && !raw.firstError.empty())
                    return fail("clang: " + FirstCxxErrorLine(raw.firstError));
                return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                        cxxSpelling));
            }
            if (!finalCached)
            {
                for (const std::string& dropped : raw.droppedCxxDefaultWrappers)
                    for (auto& record : raw.records)
                        for (auto& member : record.members)
                            for (size_t n = 0; n < member.defaultArgs.size(); ++n)
                                if (CxxDefaultWrapperName(member.linkageName, n) == dropped)
                                {
                                    member.defaultArgs[n].kind = "unsupported";
                                    member.defaultArgs[n].value.clear();
                                }
            }
            if (!finalCached && !raw.records.empty())
            {
                const auto* rawTarget = findRequestedRecord(raw.records);
                if (rawTarget == nullptr)
                    return fail(std::format("C++ type '{}' was not present in its request result",
                                            cxxSpelling));
                publishRequestSpelling(rawTarget->canonicalCtype);
            }
            if (!finalCached)
            {
                SetCInteropTargetFacts(raw);
                MapRawRecords(raw, records);
                if (!raw.functionTemplates.empty()) requestTemplates = raw.functionTemplates;
                for (const auto& rawSig : raw.sigs)
                {
                    CSigEntry sig;
                    if (MapRawSig(rawSig, sig)) requestSigs.push_back(std::move(sig));
                }
            }
            if (!finalCached)
            {
                requestBitcode = raw.bitcode;
                CFileSigCacheEntry entry;
                entry.longDoubleWidth = raw.longDoubleWidth;
                entry.longDoubleIsIEEEDouble = raw.longDoubleIsIEEEDouble;
                entry.targetTriple = raw.targetTriple;
                entry.sigs = requestSigs;
                entry.records = records;
                entry.functionTemplates = requestTemplates;
                entry.cxxBitcode = requestBitcode;
                if (raw.demandRecorded)
                {
                    entry.cxxDemandGroupKey = CxxIncrementalGroupKey(group);
                    entry.cxxDemandReplayChunk = raw.demandReplayChunk;
                }
                StoreCxxTypeRequestCache(group, requestKey, needDefinitions,
                                         std::move(entry),
                                         /*allowDisk*/ (!rejectClangErrors || raw.firstError.empty())
                                             && !raw.records.empty(),
                                         /*allowDiskReason*/
                                         rejectClangErrors && !raw.firstError.empty()
                                             ? "rejected clang error" : nullptr);
            }
        }
        if (records.empty())
            return fail(std::format("'{}' does not name a C++ class type in the imported headers",
                                    cxxSpelling));
        // A declaration-only shell loses to any group that defines the class; not memoized, so
        // the owner loop's last-resort pass replays it from the request cache.
        if (rejectOpaqueResult)
            if (const auto* target = findRegisteredRecord(records);
                target != nullptr && target->isOpaqueForward)
            {
                error = kCxxOpaqueOnlyCandidate;
                return false;
            }

        if (finalCached && ownershipProbe)
        {
            const auto* cachedTarget = findRegisteredRecord(records);
            if (cachedTarget != nullptr
                && CxxDeclaringFileBelongsToOtherImportGroup(cachedTarget->file))
                return fail(kCxxOwnershipProbeRejected);
        }

        const bool requestCacheReplay = finalCached || (cached && !needDefinitions);
        std::optional<llvm::TimeTraceScope> replayScope;
        if (requestCacheReplay)
            replayScope.emplace("CxxTypeRequestReplay", cxxSpelling);
        if (requestCacheReplay)
        {
            const auto* cachedTarget = findRegisteredRecord(records);
            if (cachedTarget == nullptr)
                return fail(std::format("C++ type '{}' was not present in its cache result",
                                        cxxSpelling));
            publishRequestSpelling(cachedTarget->canonicalCtype);
        }
        /*
         * A layout-only request ran no CodeGen, so the inline member bodies it bound are ASSUMED:
         * no module carries them. Remember who can emit each one; the companion link upgrades
         * that type to a definition request if the program calls a body nothing else provided.
         */
        if (!needDefinitions && symbolSink_ == nullptr)
            for (const CRecordEntry& record : records)
                for (const auto& member : record.members)
                    if (member.definitionAssumed && !member.linkageName.empty())
                        cxxAssumedBodyOwners_.emplace(member.linkageName, cflatName);
        const auto* registeredTarget = findRegisteredRecord(records);
        if (registeredTarget == nullptr)
            return fail(std::format("C++ type '{}' was not present in its mapped result",
                                    cxxSpelling));
        const std::string canonical = registeredTarget->canonicalCtype;
        if (!canonical.empty())
        {
            // Same canonical specialization under a second CFlat spelling (a typedef, or the same
            // arguments spelled twice): alias onto the ONE registration instead of a second struct.
            auto known = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(canonical));
            if (known != cxxForeignTypeSpellings_.end() && known->second != cflatName
                && !isUnparameterizedTemplateHit(known->second, canonical))
            {
                /*
                 * The identity is a forward-only shell an import that merely declares the class
                 * left (UT<int> under a typedef); this defining result completes it in place.
                 */
                if (auto shell = cxxRecordEntries_.find(known->second);
                    !incompleteTentative && !registeredTarget->isOpaqueForward
                    && shell != cxxRecordEntries_.end() && shell->second.isOpaqueForward)
                {
                    std::vector<CRecordEntry> completing = records;
                    CRecordEntry& target = completing[registeredTarget - records.data()];
                    target.name = known->second;
                    target.qualifiedName = shell->second.qualifiedName;
                    RequestCxxMemberTypes(completing, effectivePrefixSource, incompletePrefix);
                    if (!requestBitcode.empty() && symbolSink_ == nullptr)
                        AdoptCxxCompanionBitcode(requestBitcode);
                    RegisterCRecords(completing, fileForCxxRequest);
                    cxxCflatToCxxSpelling_[known->second] = cxxSpelling;
                    cxxTentativeTypes_.erase(known->second);
                    if (needDefinitions) cxxForeignDefinitions_.insert(known->second);
                }
                RegisterTypeAlias(cflatName, known->second);
                cxxCflatToCxxSpelling_[cflatName] = cxxSpelling;
                cxxForeignRequests_[cflatName] = "";
                if (group.primary != static_cast<size_t>(-1))
                    NoteCxxTypeOwner(cflatName, group.primary, /*overwrite*/ true);
                if (incompleteTentative)
                    cxxTentativeTypes_.insert(cflatName);
                else
                {
                    cxxTentativeTypes_.erase(cflatName);
                    if (needDefinitions) cxxForeignDefinitions_.insert(cflatName);
                }
                /*
                 * The identity this aliases onto may have been registered from a translation unit
                 * that had no body for a member (a .cpp importing an explicit instantiation
                 * registers the specialization before any CFlat line asks for it, and clang
                 * instantiates member bodies lazily). THIS request did instantiate them, so bind
                 * exactly the members that were refused - one filtered registration each, the same
                 * mechanism TryBindRefusedCxxMember uses.
                 */
                // A lazily projected identity has not refused anything yet. Project its members
                // when this request can supply a body the retained record lacked, so the rebind
                // below sees the same refusals the eager registration would have recorded.
                if (pendingCxxMemberProjections_.count(known->second) != 0
                    || pendingCxxRecordProjections_.count(known->second) != 0)
                    if (auto old = cxxRecordEntries_.find(known->second);
                        old != cxxRecordEntries_.end()
                        && std::any_of(registeredTarget->members.begin(),
                                       registeredTarget->members.end(), [&](const auto& fresh) {
                            if (!fresh.bindRefusal.empty() || fresh.isDeleted
                                || fresh.linkageName.empty() || fresh.needsLocalDefinition)
                                return false;
                            return std::any_of(old->second.members.begin(),
                                               old->second.members.end(), [&](const auto& prior) {
                                return prior.name == fresh.name
                                    && (prior.needsLocalDefinition || !prior.bindRefusal.empty()
                                        || prior.linkageName.empty());
                            });
                        }))
                        EnsureCxxRecordProjected(known->second, true);
                if (auto infoIt = cxxClasses_.find(known->second); infoIt != cxxClasses_.end()
                    && !infoIt->second.refusedMembers.empty())
                {
                    CRecordEntry rebound = *registeredTarget;
                    rebound.name = known->second;
                    std::vector<std::string> rebindable;
                    for (const auto& m : rebound.members)
                        if (m.bindRefusal.empty() && !m.isDeleted && !m.linkageName.empty()
                            && infoIt->second.refusedMembers.count(m.name) != 0)
                            rebindable.push_back(m.name);
                    if (!rebindable.empty() && !requestBitcode.empty() && symbolSink_ == nullptr)
                        AdoptCxxCompanionBitcode(requestBitcode);
                    /*
                     * Refusals are kept per member NAME. Clear the stale one BEFORE the rebind so
                     * an overload still refused (a sibling's unrequested return type) records its
                     * fresh, retryable refusal; one bound sibling must not erase it afterwards.
                     */
                    for (const auto& memberName : rebindable)
                    {
                        if (auto updated = cxxClasses_.find(known->second);
                            updated != cxxClasses_.end())
                            updated->second.refusedMembers.erase(memberName);
                        RegisterCxxClassMembers(rebound, fileForCxxRequest, memberName);
                    }
                    const auto stored = cxxRecordEntries_.insert_or_assign(known->second, rebound).first;
                    cxxRecordsToIndex_.push_back(&stored->first);
                }
                return true;
            }

            cxxForeignTypeSpellings_[SqueezeCxxSpelling(canonical)] = cflatName;
        }
        // A class member may name a second class template specialization by value (for example a
        // vector iterator). Register the outer spelling first so self-parameters and assignment
        // members do not recursively request the same specialization.
        cxxCflatToCxxSpelling_[cflatName] = cxxSpelling;
        cxxForeignRequests_[cflatName] = "";
        if (group.primary != static_cast<size_t>(-1))
            NoteCxxTypeOwner(cflatName, group.primary, /*overwrite*/ true);
        if (incompleteTentative)
            cxxTentativeTypes_.insert(cflatName);
        else
        {
            cxxTentativeTypes_.erase(cflatName);
            if (needDefinitions) cxxForeignDefinitions_.insert(cflatName);
        }
        // Nested member-type requests can refer back to the requested specialization (for
        // example an iterator's value type). Publish an opaque shell before those requests so
        // their signatures can map the self-reference; RegisterCRecords fills this shell below.
        if (dataStructures.find(cflatName) == dataStructures.end())
            CreateStructType(cflatName, {});
        {
            llvm::TimeTraceScope memberTypesScope("CxxRequestMemberTypes", cxxSpelling);
            RequestCxxMemberTypes(records, effectivePrefixSource, incompletePrefix);
        }
        if (!requestBitcode.empty() && symbolSink_ == nullptr) AdoptCxxCompanionBitcode(requestBitcode);
        // Registered BEFORE the records so a member signature naming the type itself
        // (`operator=(const vector<int>&)`, `push_back` on a nested element) maps to the CFlat name.
        {
            llvm::TimeTraceScope recordScope("CxxRequestRegisterRecords", cxxSpelling);
            RegisterCRecords(records, fileForCxxRequest);
        }
        if (upgradingTentative)
        {
            const CRecordEntry* refreshed = nullptr;
            for (const auto& candidate : records)
                if (CxxRegisteredRecordName(candidate) == cflatName) { refreshed = &candidate; break; }
            if (refreshed != nullptr)
            {
                StoreCxxRecordEntry(cflatName, *refreshed);
                /*
                 * The tentative pass saw the argument class as a forward declaration only, so
                 * every member whose signature named it by VALUE or by REFERENCE (shared_ptr's
                 * operator*, which returns 'T&') could not be mapped and was left unregistered.
                 * A member that DID bind is no better: `get()` returning `element_type*` mapped
                 * to a bare `void*` because the pointee was not a known CFlat type, so
                 * `h.get()->field` finds nothing. Re-register every bindable INSTANCE member
                 * from the complete record - drop the tentative registration for that one name
                 * first, so the refresh replaces rather than duplicates. Structors, static
                 * members and the layout are left alone; only the member signatures that could
                 * name the once-incomplete argument are rebuilt.
                 */
                std::vector<std::string> refreshNames{ "operator->" };
                {
                    std::unordered_set<std::string> queued{ "operator->" };
                    for (const auto& member : refreshed->members)
                    {
                        if (member.kind != cflat_cinterop::RawCxxMember::Instance) continue;
                        if (member.access != cflat_cinterop::AccessPublic) continue;
                        if (!member.bindRefusal.empty() || member.isDeleted) continue;
                        if (member.needsLocalDefinition || member.linkageName.empty()) continue;
                        if (!queued.insert(member.name).second) continue;
                        refreshNames.push_back(member.name);
                    }
                }
                for (const std::string& memberName : refreshNames)
                {
                    if (auto info = cxxClasses_.find(cflatName); info != cxxClasses_.end())
                    {
                        info->second.directMethods.erase(
                            std::remove_if(info->second.directMethods.begin(),
                                           info->second.directMethods.end(),
                                           [&](const auto& method) {
                                               return method.raw.name == memberName;
                                           }),
                            info->second.directMethods.end());
                        info->second.instanceMethodNames.erase(
                            std::remove(info->second.instanceMethodNames.begin(),
                                        info->second.instanceMethodNames.end(), memberName),
                            info->second.instanceMethodNames.end());
                    }
                    if (auto functions = functionTable.find(memberName);
                        functions != functionTable.end())
                    {
                        functions->second.erase(
                            std::remove_if(functions->second.begin(), functions->second.end(),
                                           [&](const auto& symbol) {
                                               return !symbol.Parameters.empty()
                                                   && symbol.Parameters[0].TypeName == cflatName;
                                           }),
                            functions->second.end());
                    }
                    // Clear before re-registering, so a still-refused overload keeps its refusal.
                    if (auto updated = cxxClasses_.find(cflatName); updated != cxxClasses_.end())
                        updated->second.refusedMembers.erase(memberName);
                    RegisterCxxClassMembers(*refreshed, fileForCxxRequest, memberName);
                }
            }
        }
        // A header import may already have laid out this class while refusing an inline or
        // template member whose body was absent from that extraction. The request above has
        // definitions enabled, but RegisterCRecords intentionally does not replace a non-opaque
        // existing layout. Rebind only those previously refused members from the fresh record;
        // this keeps overload registration idempotent while making the on-demand definition
        // request visible to the original CFlat type.
        if (auto existing = cxxClasses_.find(cflatName); existing != cxxClasses_.end())
        {
            const CRecordEntry* refreshed = nullptr;
            for (const auto& candidate : records)
                if (CxxRegisteredRecordName(candidate) == cflatName) { refreshed = &candidate; break; }
            if (refreshed != nullptr)
            {
                std::vector<std::string> rebind;
                for (auto& [name, refusal] : existing->second.refusedMembers)
                {
                    if (!refusal.starts_with("has no definition cflat can reach:")) continue;
                    // NOINC2: the one-shot body request found that body reaching a clang error;
                    // its verdict replaces the missing-body refusal, as the demand check's does.
                    if (!UseCxxIncrementalRequests() && cxxMemberBodyRequest_ == name)
                        if (auto verdict = std::find_if(refreshed->members.begin(), refreshed->members.end(),
                                [&](const auto& candidate) {
                                    return candidate.name == name && !candidate.refusalCause.empty()
                                        && candidate.bindRefusal.starts_with("cannot be instantiated");
                                });
                            verdict != refreshed->members.end())
                        {
                            refusal = verdict->bindRefusal + " (clang: "
                                + CxxFirstDiagnosticLine(verdict->refusalCause) + ")";
                            continue;
                        }
                    auto member = std::find_if(refreshed->members.begin(), refreshed->members.end(),
                        [&](const auto& candidate) {
                            return candidate.name == name && candidate.bindRefusal.empty()
                                && !candidate.needsLocalDefinition && !candidate.linkageName.empty();
                    });
                    if (member != refreshed->members.end()) rebind.push_back(name);
                }
                const auto oldRecord = cxxRecordEntries_.find(cflatName);
                const bool hadMissingCtor = oldRecord != cxxRecordEntries_.end()
                    && std::any_of(oldRecord->second.members.begin(), oldRecord->second.members.end(),
                        [](const auto& member) {
                            return member.kind == cflat_cinterop::RawCxxMember::Constructor
                                && member.needsLocalDefinition;
                        });
                if (hadMissingCtor)
                {
                    auto ctor = std::find_if(refreshed->members.begin(), refreshed->members.end(),
                        [](const auto& member) {
                            return member.kind == cflat_cinterop::RawCxxMember::Constructor
                                && member.bindRefusal.empty() && !member.needsLocalDefinition
                                && !member.linkageName.empty();
                        });
                    if (ctor != refreshed->members.end()) rebind.push_back(ctor->name);
                }
                const bool hadMissingDtor = oldRecord != cxxRecordEntries_.end()
                    && std::any_of(oldRecord->second.members.begin(), oldRecord->second.members.end(),
                        [](const auto& member) {
                            return member.kind == cflat_cinterop::RawCxxMember::Destructor
                                && member.needsLocalDefinition;
                        });
                if (hadMissingDtor)
                {
                    auto dtor = std::find_if(refreshed->members.begin(), refreshed->members.end(),
                        [](const auto& member) {
                            return member.kind == cflat_cinterop::RawCxxMember::Destructor
                                && member.bindRefusal.empty() && !member.needsLocalDefinition
                                && !member.linkageName.empty();
                        });
                    if (dtor != refreshed->members.end()) rebind.push_back(dtor->name);
                }
                // Clear the stale refusal BEFORE the rebind: a member that is refused again for
                // a new reason (an unrequested return type) must keep that retryable refusal.
                for (const std::string& name : rebind)
                {
                    if (auto updated = cxxClasses_.find(cflatName);
                        updated != cxxClasses_.end())
                        updated->second.refusedMembers.erase(name);
                    RegisterCxxClassMembers(*refreshed, fileForCxxRequest, name);
                }
            }
        }
        if (requestCacheReplay) RebindCxxCachedSignatures(requestSigs);
        {
            llvm::TimeTraceScope sigScope("CxxRequestRegisterSignatures",
                                          std::to_string(requestSigs.size()));
            RegisterCSignatures(requestSigs, fileForCxxRequest);
        }
        {
            llvm::TimeTraceScope templateScope("CxxRequestRegisterTemplates",
                                               std::to_string(requestTemplates.size()));
            RegisterCxxFunctionTemplates(requestTemplates, group.primary, fileForCxxRequest);
        }
        if (dataStructures.find(cflatName) == dataStructures.end())
        {
            cxxCflatToCxxSpelling_.erase(cflatName);
            return fail(std::format("C++ type '{}' could not be laid out for cflat", cxxSpelling));
        }
        return true;
    }

bool LLVMBackend::RequestGeneratedCxxType(
    const std::string& cflatName, const std::string& cxxSpelling,
    const std::string& source, llvm::StructType* literalType,
    const std::vector<DeclTypeAndValue>& fields, std::string& error, size_t ownerGroup,
    const std::set<std::string>& overrideNames)
{
        if (cflatName.empty() || cxxSpelling.empty() || source.empty() || literalType == nullptr)
        {
            error = "generated C++ struct request has incomplete source or layout";
            return false;
        }
        // The generated wrapper has C++ special members and uses the C++ global allocator for
        // heap objects, so a standalone [cpp] struct still needs the C++ link/runtime path.
        cppInteropUsed_ = true;
        generatedCxxRecords_[cflatName] = {
            literalType, fields, overrideNames, source, ownerGroup
        };

        // A generated class has no header of its own and contains only its CFlat byte block, so
        // use one synthetic header-free group instead of reparsing an unrelated import group.
        const size_t groupIndex = ownerGroup == static_cast<size_t>(-1)
            ? FindOrAddCxxImportGroup({}, {}) : ownerGroup;
        CxxRequestGroup group = MakeCxxRequestGroup(groupIndex, {});
        if (group.headers.empty()) group.label = "<generated C++ struct>";
        CxxRequestGroupScope groupScope(*this, &group);
        return RequestCxxForeignType(cflatName, cxxSpelling, error,
                                     /*needDefinitions*/ true,
                                     /*explicitInstantiation*/ false,
                                     /*tentative*/ false,
                                     /*extraSource*/ {}, source);
    }

bool LLVMBackend::GetGeneratedCxxFieldBlock(const std::string& typeName,
                                            uint64_t& start, uint64_t& length) const
{
        auto generated = generatedCxxRecords_.find(typeName);
        auto data = dataStructures.find(typeName);
        if (generated == generatedCxxRecords_.end() || data == dataStructures.end()
            || generated->second.literalType == nullptr || data->second.StructType == nullptr)
            return false;
        const auto& fields = data->second.StructFields;
        auto first = std::find_if(fields.begin(), fields.end(),
            [](const DeclTypeAndValue& f) { return f.IsCflatOwned; });
        if (first == fields.end()) return false;
        const unsigned index = static_cast<unsigned>(first - fields.begin());
        const auto& dl = module->getDataLayout();
        start = dl.getStructLayout(data->second.StructType)->getElementOffset(index);
        length = dl.getTypeAllocSize(generated->second.literalType);
        if (start + length > dl.getTypeAllocSize(data->second.StructType))
        {
            LogErrorMessage("generated C++ struct '{}' has an invalid CFlat field block",
                            { DisplayCxxClassName(typeName) });
            return false;
        }
        return true;
    }

/*
 * The nested specializations a record's members expose (a container's iterator, a smart pointer's
 * pointee), in the order RequestCxxMemberTypes requests them.
 */
void LLVMBackend::CollectCxxMemberRequestItems(const std::vector<CRecordEntry>& records,
                                               std::vector<CxxRequestItem>& out)
{
        std::unordered_set<std::string> seen;
        for (const CRecordEntry& record : records)
        {
            // Registration keeps the non-const twin of a const method (CFlat drops const), so the
            // const overload's iterator type (`const_iterator`) would be requested and never bound.
            std::unordered_set<std::string> nonConstNames;
            for (const auto& member : record.members)
                if (!member.isConst) nonConstNames.insert(member.name);
            for (const auto& member : record.members)
            {
                const bool exposesPointee = member.name == "operator->"
                                         || member.name == "operator*";
                const bool exposesIterator = member.name == "begin"
                                          || member.name == "end";
                if (!exposesPointee && !exposesIterator) continue;
                if (member.isConst && nonConstNames.count(member.name) != 0) continue;
                std::vector<std::string> spellings = member.paramTypes;
                spellings.push_back(member.retType);
                for (const std::string& spelling : spellings)
                {
                    std::string named = CxxMemberValueSpelling(spelling);
                    if (named.find('<') == std::string::npos
                        || named.find('(') != std::string::npos
                        || named.find("type-parameter-") != std::string::npos)
                        continue;
                    TypeAndValue mapped;
                    bool mappedForeign = false;
                    if (TryMapCxxForeignSpelling(named, mapped, mappedForeign) && mappedForeign) continue;
                    const std::string identity = CanonicalCxxForeignIdentity(named);
                    if (identity.empty()) continue;
                    if (!seen.insert(SqueezeCxxSpelling(named)).second) continue;
                    CxxRequestItem item;
                    item.cflatName = identity;
                    item.cxxSpelling = named;
                    item.needDefinitions = exposesIterator;
                    item.explicitInstantiation = false;
                    out.push_back(std::move(item));
                }
            }
        }
}

/*
 * A by-value `std::` specialization field of an imported C++ record is laid out as opaque bytes
 * of clang's size and alignment (RegisterCRecords). The first member access through such a field
 * requests the specialization under its resolved CFlat identity (the closure identity for
 * std::function) and returns the field's class type; the owner's layout never changes, so a
 * program that never touches the field issues no request. False when it is not such a field.
 */
