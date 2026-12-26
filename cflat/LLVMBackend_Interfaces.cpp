#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Support/xxhash.h>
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
#include <unordered_set>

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

// ---- Definitions moved out of LLVMBackend.h (Interfaces) ----

void LLVMBackend::CreateInterfaceDefinition(const std::string& name, const std::vector<std::string>& parentNames,
                                   std::vector<InterfaceMethod> methods, std::vector<TypeAndValue> fields,
                                   const std::string& definitionSite)
{
        std::string rejectedSiteKey = name + "\n" + definitionSite;
        if (!definitionSite.empty() && rejectedInterfaceDefSites_.count(rejectedSiteKey) != 0)
        {
            auto messageIt = rejectedInterfaceDefMessages_.find(rejectedSiteKey);
            if (messageIt != rejectedInterfaceDefMessages_.end()
                && !expectedError.empty() && messageIt->second.find(expectedError) != std::string::npos)
            {
                if (!diagnosticSink_)
                {
                    NotePrintedDiagnostic("PASS: expected error received");
                    std::cout << "PASS: expected error received\n";
                }
                throw ExpectedErrorReceived{};
            }
            return;
        }

        // A second interface definition claiming a registered name used to overwrite it in
        // silence, so every use of the first one dispatched through the second one's contract.
        if (!definitionSite.empty())
        {
            auto siteIt = interfaceDefSites.find(name);
            if (siteIt != interfaceDefSites.end() && siteIt->second != definitionSite
                && !IsSameCoreFileDefSite(siteIt->second, definitionSite))
            {
                rejectedInterfaceDefSites_.insert(rejectedSiteKey);
                bool siteIsCore = coreInterfaceDefs_.count(name) != 0;
                std::string displaySite = ShortenDefSiteForDisplay(siteIt->second, siteIsCore);
                std::string message;
                if (siteIsCore)
                    message = std::format(
                        "interface '{}' collides with the core library interface of the same name "
                        "defined at {} - declare it inside a namespace, or rename it (an interface "
                        "name must be unique within its namespace)", name, displaySite);
                else
                    message = std::format(
                        "interface '{}' is already defined at {} - an interface name must be unique "
                        "within its namespace", name, displaySite);
                rejectedInterfaceDefMessages_[rejectedSiteKey] = message;
                // Keep the normal basename prefix unless this collision has two files with the
                // same basename; then disambiguate the reported occurrence as well as the def-site.
                auto currentPath = std::filesystem::path(currentSourceFilePath_);
                auto priorPath = DefSitePath(siteIt->second);
                if (!currentPath.empty() && !priorPath.empty()
                    && currentPath.filename() == priorPath.filename())
                {
                    std::string currentSite = currentSourceFilePath_
                        + std::format("({},{})", currentLine, currentColumn);
                    std::string displayCurrent = ShortenDefSiteForDisplay(currentSite, currentSourceIsCore_);
                    displayCurrent.resize(displayCurrent.rfind('('));
                    ReportingFileScope reportScope(this, displayCurrent, currentLine, currentColumn);
                    LogRawError(std::move(message));
                    return;
                }
                LogRawError(std::move(message));
                return;
            }
        }

        // A CFlat interface value is a fat pointer; a WinMD interface is a COM struct with an
        // lpVtbl. If a name meant both, the use site would GEP the fat pointer as a COM struct and
        // emit invalid IR. WinMD types are registered fully qualified so they can never take a bare
        // name - the only way back into that state is a `using` alias claiming this one. Reject it.
        std::string aliasedName = ResolveTypeAlias(name);
        if (aliasedName != name && IsWinrtProjectedType(aliasedName))
        {
            LogErrorMessage(
                "interface '{}' collides with the WinMD alias 'using {} = {};' - rename one of them "
                "(a WinMD type and a CFlat interface cannot share a name)", { name, name, aliasedName });
            return;
        }

        // Recorded only once every rejection above is past, so the site map never claims a name
        // that interfaceTable does not actually hold (LogError throws out of this function).
        if (!definitionSite.empty())
        {
            interfaceDefSites[name] = definitionSite;
            if (currentSourceIsCore_)
                coreInterfaceDefs_.insert(name);
            else
                coreInterfaceDefs_.erase(name);
        }

        // Prepend inherited methods and fields from parent interfaces (in order)
        std::vector<InterfaceMethod> inherited;
        std::vector<TypeAndValue> inheritedFields;
        for (const auto& parentName : parentNames)
        {
            const auto* parentMethods = FindInterface(parentName);
            if (parentMethods == nullptr)
            {
                LogErrorMessage("unknown parent interface: '{}'", { parentName });
                continue;
            }
            for (const auto& m : *parentMethods)
                inherited.push_back(m);
            if (auto fit = interfaceFields.find(parentName); fit != interfaceFields.end())
                for (const auto& f : fit->second)
                    inheritedFields.push_back(f);
        }
        inherited.insert(inherited.end(), methods.begin(), methods.end());
        inheritedFields.insert(inheritedFields.end(), fields.begin(), fields.end());
        interfaceTable[name] = std::move(inherited);
        interfaceLeafNames_.emplace(LeafName(name));
        interfaceFields[name] = std::move(inheritedFields);
        interfaceParents[name] = parentNames;
    }

const std::vector<LLVMBackend::TypeAndValue>* LLVMBackend::GetInterfaceFields(const std::string& ifaceName) const
{
        auto it = interfaceFields.find(ResolveTypeAlias(ifaceName));
        return it == interfaceFields.end() ? nullptr : &it->second;
    }

int LLVMBackend::InterfaceFieldIndex(const std::string& ifaceName, const std::string& fieldName) const
{
        const auto* fields = GetInterfaceFields(ifaceName);
        if (fields == nullptr) return -1;
        for (int i = 0; i < (int)fields->size(); i++)
            if ((*fields)[i].VariableName == fieldName) return i;
        return -1;
    }

size_t LLVMBackend::InterfaceFieldCount(const std::string& ifaceName) const
{
        const auto* fields = GetInterfaceFields(ifaceName);
        return fields == nullptr ? 0 : fields->size();
    }

bool LLVMBackend::IsPrimitiveTypeName(const std::string& name)
{
        static const std::unordered_set<std::string> primitives = {
            "int", "char", "short", "long", "ulong", "bool", "void",
            "float", "double", "longdouble",
            "i8", "i16", "i32", "i64", "i128",
            "u8", "u16", "u32", "u64", "u128", "c8", "c16", "c32", "wchar",
        };
        return primitives.count(name) > 0;
    }

void LLVMBackend::RegisterTypeAlias(const std::string& alias, const std::string& target,
                                    uint32_t constMask, bool genericDerived)
{
        if (!aliasScopeStack_.empty())
        {
            aliasScopeStack_.back().typeAliases[alias] = target;
            aliasScopeStack_.back().typeAliasConstMasks[alias] = constMask;
            if (genericDerived)
                aliasScopeStack_.back().genericDerivedTypeAliases.insert(alias);
            else
                aliasScopeStack_.back().genericDerivedTypeAliases.erase(alias);
            return;
        }
        RegisterScopedName(typeAliases, alias, target);
        NoteTypeAliasKey(alias);   // the scoped key keeps alias's last segment
        RegisterScopedName(typeAliasConstMasks, alias, constMask);
    }

void LLVMBackend::RegisterFunctionTypeAlias(const std::string& alias, const TypeAndValue& target)
{
        if (!aliasScopeStack_.empty())
        {
            aliasScopeStack_.back().functionTypeAliases[alias] = target;
            return;
        }
        RegisterScopedName(functionTypeAliases, alias, target);
    }

bool LLVMBackend::TypeAliasLeavesUnchanged(const std::string& name, std::string_view leaf) const
{
        return !typeAliasLeafNames_.contains(leaf)
            && (cxxLazyGlobalTypedefs_.empty() || cxxLazyGlobalTypedefs_.count(name) == 0)
            && (aggregateAliasScopes_.empty() || !aggregateAliasMemberNames_.contains(leaf))
            && std::ranges::none_of(aliasScopeStack_, [&](const AliasScopeFrame& frame) {
                   return !frame.typeAliases.empty() && frame.typeAliases.count(name) != 0; });
    }

std::string LLVMBackend::ResolveTypeAlias(const std::string& name) const
{
        for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
        {
            if (frame.typeAliases.empty()) continue;
            auto it = frame.typeAliases.find(name);
            if (it != frame.typeAliases.end()) return it->second;
        }
        // A leaf no typeAliases key has cannot match any scoped candidate of `name`.
        const std::string_view leaf = LeafName(name);
        if (typeAliasLeafNames_.contains(leaf))
            if (const std::string* found = FindFirstVisibleScoped(typeAliases, name)) return *found;
        if (!cxxLazyGlobalTypedefs_.empty() && cxxLazyGlobalTypedefs_.count(name) != 0
            && const_cast<LLVMBackend*>(this)->MaterializeCxxGlobalTypedef(name))
            if (const std::string* found = FindFirstVisibleScoped(typeAliases, name)) return *found;
        // `Owner.name` naming a `using` member of a CFlat aggregate (`Plain.Id`, `ns.Box$int.T`).
        // Only an owner that saved an alias frame qualifies, so a C++ or namespace path is a miss.
        if (!aggregateAliasScopes_.empty())
            if (const size_t dot = name.size() - leaf.size() - 1; leaf.size() + 1 < name.size() && !leaf.empty()
                && aggregateAliasMemberNames_.contains(leaf))
            {
                std::string owner = name.substr(0, dot);
                auto frame = aggregateAliasScopes_.find(owner);
                if (frame == aggregateAliasScopes_.end())
                {
                    owner = ResolveQualifiedName(ResolveTypeAlias(owner));
                    frame = aggregateAliasScopes_.find(owner);
                }
                if (frame != aggregateAliasScopes_.end())
                    if (auto it = frame->second.typeAliases.find(name.substr(dot + 1));
                        it != frame->second.typeAliases.end())
                        return it->second;
            }
        return name;
    }

bool LLVMBackend::IsGenericDerivedTypeAlias(const std::string& name) const
{
        for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
            if (frame.typeAliases.count(name) != 0)
                return frame.genericDerivedTypeAliases.count(name) != 0;

        if (!aggregateAliasScopes_.empty())
            if (size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0 && dot + 1 < name.size()
                && aggregateAliasMemberNames_.contains(std::string_view(name).substr(dot + 1)))
            {
                const std::string member = name.substr(dot + 1);
                std::string owner = name.substr(0, dot);
                auto frame = aggregateAliasScopes_.find(owner);
                if (frame == aggregateAliasScopes_.end())
                {
                    owner = ResolveQualifiedName(ResolveTypeAlias(owner));
                    frame = aggregateAliasScopes_.find(owner);
                }
                if (frame != aggregateAliasScopes_.end() && frame->second.typeAliases.count(member) != 0)
                    return frame->second.genericDerivedTypeAliases.count(member) != 0;
            }
        return false;
    }

uint32_t LLVMBackend::ResolveTypeAliasConstMask(const std::string& name) const
{
        for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
            if (auto it = frame.typeAliasConstMasks.find(name); it != frame.typeAliasConstMasks.end())
                return it->second;
        if (const uint32_t* found = FindFirstVisibleScoped(typeAliasConstMasks, name)) return *found;
        if (!aggregateAliasScopes_.empty())
            if (size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0 && dot + 1 < name.size()
                && aggregateAliasMemberNames_.contains(std::string_view(name).substr(dot + 1)))
            {
                std::string owner = name.substr(0, dot);
                auto frame = aggregateAliasScopes_.find(owner);
                if (frame == aggregateAliasScopes_.end())
                {
                    owner = ResolveQualifiedName(ResolveTypeAlias(owner));
                    frame = aggregateAliasScopes_.find(owner);
                }
                if (frame != aggregateAliasScopes_.end())
                    if (auto it = frame->second.typeAliasConstMasks.find(name.substr(dot + 1));
                        it != frame->second.typeAliasConstMasks.end())
                        return it->second;
            }
        return 0;
    }

bool LLVMBackend::EnsureCxxNestedInstanceRecord(const std::string& key)
{
        if (IsCxxForeignTypeRegistered(key)) return true;
        if (!HasCxxImportGroup() || key.find('$') == std::string::npos) return false;
        // The longest registered prefix whose '$'-free tail is a chain of nested type names.
        for (size_t dot = key.rfind('.'); dot != std::string::npos && dot > 0;
             dot = key.rfind('.', dot - 1))
        {
            const std::string tail = key.substr(dot + 1);
            std::string owner = key.substr(0, dot);
            if (tail.find('$') != std::string::npos || !IsCxxForeignTypeRegistered(owner)) continue;
            for (size_t begin = 0; begin <= tail.size();)
            {
                const size_t end = std::min(tail.find('.', begin), tail.size());
                const std::string next = owner + "." + tail.substr(begin, end - begin);
                std::string error;
                // The canonical owner spelling: the instance key itself is no C++ name.
                if (!IsCxxForeignTypeRegistered(next)
                    && !TryRequestCxxMemberTemplateType(owner, tail.substr(begin, end - begin), {}, next, error))
                    return false;
                owner = ResolveTypeAlias(next);
                begin = end + 1;
            }
            return IsCxxForeignTypeRegistered(key);
        }
        return false;
}

std::string LLVMBackend::ResolveMemberType(const std::string& owner, const std::string& member,
                                           MemberTypeResult& result)
{
        result = MemberTypeResult::Found;
        std::string key = owner + "." + member;
        const bool cxxOwner = IsCxxForeignTypeRegistered(owner);
        if (!cxxOwner)
        {
            // A nested aggregate (`Outer.Inner`) is registered under its dotted key.
            if (dataStructures.count(key) != 0 || HasInterface(key)) return key;
            auto frame = aggregateAliasScopes_.find(owner);
            if ((frame == aggregateAliasScopes_.end() || provisionalAggregateAliasScopes_.count(owner) != 0)
                && ensureAggregateAliases_ && ensureAggregateAliases_(owner))
                frame = aggregateAliasScopes_.find(owner);
            if (frame != aggregateAliasScopes_.end())
                if (auto it = frame->second.typeAliases.find(member); it != frame->second.typeAliases.end())
                    return it->second;
            auto ds = dataStructures.find(owner);
            if (ds == dataStructures.end() && frame == aggregateAliasScopes_.end())
            {
                result = MemberTypeResult::NotARecord;
                return {};
            }
            bool isValueMember = functionTable.count(key) != 0;
            if (auto names = aggregateValueMembers_.find(owner); names != aggregateValueMembers_.end())
                isValueMember = isValueMember || names->second.count(member) != 0;
            if (ds != dataStructures.end())
                for (const auto& field : ds->second.StructFields)
                    if (field.VariableName == member) isValueMember = true;
            result = isValueMember ? MemberTypeResult::NotAType : MemberTypeResult::NotFound;
            if (result == MemberTypeResult::NotFound)
                return MainListener::ResolveFunctionTypeAliasMember(this, owner, member, &result);
            return {};
        }
        // C++ record: a member typedef / nested type, requested once under `owner.member`.
        // A nested enum binds as an enum type (backing type registered, no record).
        if (IsCxxForeignTypeRegistered(key) || dataStructures.count(key) != 0
            || enumBackingTypes.count(key) != 0)
            return key;
        if (std::string aliased = ResolveTypeAlias(key); aliased != key)
            return aliased;
        if (auto seen = cxxForeignRequests_.find(key); seen != cxxForeignRequests_.end())
        {
            if (seen->second.empty())
                return key;   // an earlier request bound it (empty entry = success)
            result = MemberTypeResult::NotFound;
            return {};
        }
        const std::string spelling = cxxCflatToCxxSpelling_.at(owner) + "::" + member;
        std::string error;
        bool bound = false;
        if (auto group = cxxTypeOwnerGroup_.find(owner); group != cxxTypeOwnerGroup_.end())
        {
            CxxRequestGroup request = MakeCxxClassRequestGroup(group->second, owner);
            if (!request.headers.empty())
            {
                CxxRequestGroupScope scope(*this, &request);
                bound = RequestCxxForeignType(key, spelling, error);
            }
        }
        else if (activeCxxRequestGroup_ != nullptr)
            bound = RequestCxxForeignType(key, spelling, error);
        if (!bound)
        {
            cxxForeignRequests_[key] = error.empty() ? "unresolved" : error;
            result = MemberTypeResult::NotFound;
            return {};
        }
        if (std::string aliased = ResolveTypeAlias(key); aliased != key)
            return aliased;
        return key;
}

std::string LLVMBackend::MemberTypeErrorMessage(const std::string& ownerDisplay,
                                                const std::string& member,
                                                MemberTypeResult result)
{
        switch (result)
        {
        case MemberTypeResult::NotAType:
            return LocalizeMessage("'{}' is a member of '{}' but not a type", { member, ownerDisplay });
        case MemberTypeResult::NotARecord:
            return LocalizeMessage("'{}' is not a struct or class, so '{}.{}' does not name a member type",
                                   { ownerDisplay, ownerDisplay, member });
        default:
            return LocalizeMessage("'{}' has no member type named '{}'", { ownerDisplay, member });
        }
}

const LLVMBackend::TypeAndValue* LLVMBackend::FindFunctionTypeAlias(const std::string& name) const
{
        for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
        {
            auto it = frame.functionTypeAliases.find(name);
            if (it != frame.functionTypeAliases.end()) return &it->second;
        }
        if (const TypeAndValue* found = FindFirstVisibleScoped(functionTypeAliases, name)) return found;
        if (!cxxLazyGlobalTypedefs_.empty() && cxxLazyGlobalTypedefs_.count(name) != 0
            && const_cast<LLVMBackend*>(this)->MaterializeCxxGlobalTypedef(name))
            return FindFirstVisibleScoped(functionTypeAliases, name);
        if (size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0 && dot + 1 < name.size())
        {
            std::string owner = name.substr(0, dot);
            auto frame = aggregateAliasScopes_.find(owner);
            if (frame == aggregateAliasScopes_.end())
            {
                owner = ResolveTypeAlias(ResolveQualifiedName(owner));
                frame = aggregateAliasScopes_.find(owner);
            }
            if (frame != aggregateAliasScopes_.end())
                if (auto it = frame->second.functionTypeAliases.find(name.substr(dot + 1));
                    it != frame->second.functionTypeAliases.end())
                    return &it->second;
        }
        return nullptr;
    }

bool LLVMBackend::NativeTypeShadowsFunctionAlias(const std::string& name) const
{
        return dataStructures.count(name) > 0 || enumBackingTypes.count(name) > 0 || HasInterface(name);
}

const LLVMBackend::TypeAndValue* LLVMBackend::FindOrRequestFunctionTypeAlias(
    const std::string& name)
{
        std::string aliasName = name;
        // A plain alias can name a function-type alias. Follow that chain before treating the
        // spelling as a possible imported C++ typedef.
        for (int depth = 0; depth < 16; ++depth)
        {
            if (const TypeAndValue* found = FindFunctionTypeAlias(aliasName)) return found;
            std::string resolved = ResolveTypeAlias(aliasName);
            if (resolved == aliasName) break;
            aliasName = std::move(resolved);
        }
        if (!HasCxxImportGroup() || name.find('.') == std::string::npos
            || name.find_first_of("<>$*[ ") != std::string::npos || IsKnownTypeName(name))
            return nullptr;
        const std::string resolved = ResolveQualifiedName(name);
        std::string error;
        if (!TryRequestCxxType(resolved, {}, resolved, error)) return nullptr;
        return FindFunctionTypeAlias(resolved);
    }

void LLVMBackend::PushAliasScope()
{
        aliasScopeStack_.emplace_back();
    }

LLVMBackend::AliasScopeFrame LLVMBackend::PopAliasScope()
{
        if (aliasScopeStack_.empty()) return {};
        AliasScopeFrame frame = std::move(aliasScopeStack_.back());
        aliasScopeStack_.pop_back();
        return frame;
    }

void LLVMBackend::PushAggregateAliasScope(const std::string& aggregateName)
{
        auto it = aggregateAliasScopes_.find(aggregateName);
        if (it == aggregateAliasScopes_.end())
            PushAliasScope();
        else
            aliasScopeStack_.push_back(it->second);
    }

void LLVMBackend::SaveAggregateAliasScope(const std::string& aggregateName, bool provisional)
{
        if (aliasScopeStack_.empty()) return;
        // A provisional (scan) frame never replaces an authoritative one.
        if (provisional && aggregateAliasScopes_.count(aggregateName) != 0
            && provisionalAggregateAliasScopes_.count(aggregateName) == 0)
            return;
        aggregateAliasScopes_[aggregateName] = aliasScopeStack_.back();
        for (const auto& [alias, target] : aliasScopeStack_.back().typeAliases)
            aggregateAliasMemberNames_.emplace(alias);
        if (provisional) provisionalAggregateAliasScopes_.insert(aggregateName);
        else provisionalAggregateAliasScopes_.erase(aggregateName);
    }

bool LLVMBackend::AliasInCurrentScope(const std::string& alias) const
{
        if (aliasScopeStack_.empty()) return false;
        const auto& frame = aliasScopeStack_.back();
        return frame.typeAliases.count(alias) != 0 || frame.functionTypeAliases.count(alias) != 0;
    }

void LLVMBackend::RegisterManglingAlias(const std::string& alias, const std::string& target)
{
        // Inside a body the scanner has an alias frame open: the rename belongs to THAT scope, not
        // to the file, so it never displaces (or outlives) a file-scope alias of the same name.
        if (!aliasScopeStack_.empty())
        {
            aliasScopeStack_.back().typeAliases[alias] = target;
            return;
        }
        RegisterScopedName(manglingAliases_, alias, target);
        manglingAliasLeafNames_.emplace(LeafName(alias));   // the scoped key keeps alias's last segment
    }

std::string LLVMBackend::ResolveManglingAlias(const std::string& name) const
{
        std::string cur = name;
        for (int guard = 0; guard < 8; ++guard)
        {
            bool found = false;
            // A body-scope `using` shadows the file-scope one of the same name: the innermost
            // active alias frame answers first, the flat file-scope map only after them.
            bool shadowed = false;
            for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
            {
                if (frame.functionTypeAliases.count(cur) != 0) return cur;
                auto it = frame.typeAliases.find(cur);
                if (it == frame.typeAliases.end()) continue;
                shadowed = true;
                // Not a pure rename (`using P = int*;`): opaque to the mangler, and it still
                // shadows, so the outer binding must not be folded in its place.
                if (!IsBareTypeName(it->second) || it->second == cur) return cur;
                cur = it->second;
                found = true;
                break;
            }
            if (shadowed) { if (found) continue; return cur; }
            if (const std::string* target = LeafMayBeIn(manglingAliasLeafNames_, cur)
                    ? FindFirstVisibleScoped(manglingAliases_, cur) : nullptr)
            {
                if (*target == cur) return cur;
                cur = *target;
                found = true;
            }
            if (!found) break;
        }
        return cur;
    }

void LLVMBackend::RegisterManglingPointerAlias(const std::string& alias, const std::string& target)
{
        // Body-scope aliases are not pre-registered; a frame open here means the scan is inside a
        // body, where the alias belongs to that frame exactly as a pure rename does.
        if (!aliasScopeStack_.empty())
        {
            aliasScopeStack_.back().typeAliases[alias] = target;
            return;
        }
        RegisterScopedName(manglingPointerAliases_, alias, target);
        manglingPointerAliasLeafNames_.emplace(LeafName(alias));
    }

std::string LLVMBackend::ResolveManglingPointerAlias(const std::string& name) const
{
        for (const auto& frame : std::ranges::reverse_view(aliasScopeStack_))
        {
            if (frame.functionTypeAliases.count(name) != 0) return {};
            auto it = frame.typeAliases.find(name);
            if (it != frame.typeAliases.end())
                return it->second != name ? it->second : std::string{};
        }
        if (!LeafMayBeIn(manglingPointerAliasLeafNames_, name)) return {};
        if (const std::string* target = FindFirstVisibleScoped(manglingPointerAliases_, name))
            if (*target != name) return *target;
        return {};
    }

void LLVMBackend::RegisterGenericBaseAlias(const std::string& alias, const std::string& target)
{
        RegisterScopedName(genericBaseAliases_, alias, target);
        genericBaseAliasLeafNames_.emplace(LeafName(alias));
    }

bool LLVMBackend::IsGenericBaseAlias(const std::string& name) const
{
        return LeafMayBeIn(genericBaseAliasLeafNames_, name)
            && FindFirstVisibleScoped(genericBaseAliases_, name) != nullptr;
    }

std::string LLVMBackend::ResolveGenericBaseAlias(const std::string& base) const
{
        // An alias TARGET is explicit and already resolved at its declaration site: returning it
        // verbatim is what stops a global `using GBox = Box;` naming NS.Box inside `namespace NS`.
        if (LeafMayBeIn(genericBaseAliasLeafNames_, base))
            if (const std::string* target = FindFirstVisibleScoped(genericBaseAliases_, base))
                return *target;
        return ResolveGenericTemplateBase(base);
    }

void LLVMBackend::RegisterCxxAliasPattern(const std::string& alias, CxxAliasPattern pattern)
{
        RegisterScopedName(cxxAliasPatterns_, alias, std::move(pattern));
    }

namespace
{
    // Replace whole-identifier occurrences of an alias parameter inside a nested pattern argument
    // ("alnp.NBox<T, 9>" with T = int). Only complete identifiers match, so `TT` is left alone.
    std::string SubstituteAliasParams(const std::string& text,
        const std::unordered_map<std::string, std::string>& binding)
    {
        std::string out;
        size_t i = 0;
        while (i < text.size())
        {
            const unsigned char c = (unsigned char)text[i];
            if (std::isalpha(c) == 0 && c != '_')
            {
                out.push_back(text[i++]);
                continue;
            }
            size_t j = i;
            while (j < text.size()
                   && (std::isalnum((unsigned char)text[j]) != 0 || text[j] == '_'))
                ++j;
            const std::string word = text.substr(i, j - i);
            auto it = binding.find(word);
            out += it != binding.end() ? it->second : word;
            // A pack expansion `P...` spells the joined list; the ellipsis is not part of it.
            if (it != binding.end() && text.compare(j, 3, "...") == 0) j += 3;
            i = j;
        }
        return out;
    }

    // Whole-identifier containment, so `TT` does not match `T`.
    bool MentionsIdentifier(const std::string& text, const std::string& name)
    {
        for (size_t at = 0; (at = text.find(name, at)) != std::string::npos; at += name.size())
        {
            const size_t end = at + name.size();
            const bool leftOk = at == 0
                || (std::isalnum((unsigned char)text[at - 1]) == 0 && text[at - 1] != '_');
            const bool rightOk = end == text.size()
                || (std::isalnum((unsigned char)text[end]) == 0 && text[end] != '_');
            if (leftOk && rightOk) return true;
        }
        return false;
    }

    // Start of the template argument that the "..." at `ellipsis` expands: scanning back to the
    // enclosing `<`, `(` or `,` at the same nesting, so `T*`, `const T&`, `Box<T>`, `(I > 1)` and
    // `typename W<T>::type` are each one pattern. Angle brackets inside parentheses do not count.
    // npos when unbalanced.
    size_t PackPatternStart(const std::string& text, size_t ellipsis, size_t floor)
    {
        int parens = 0;
        int angles = 0;
        size_t p = ellipsis;
        while (p > floor)
        {
            const char c = text[p - 1];
            if (c == ')' || c == ']') ++parens;
            else if (c == '(' || c == '[')
            {
                if (parens == 0) break;
                --parens;
            }
            else if (parens == 0 && c == '>') ++angles;
            else if (parens == 0 && c == '<')
            {
                if (angles == 0) break;
                --angles;
            }
            else if (parens == 0 && c == ',' && angles == 0) break;
            --p;
        }
        if (parens != 0 || angles != 0) return std::string::npos;
        while (p < ellipsis && text[p] == ' ') ++p;
        return p;
    }


    // Brings a substituted pattern piece to the spelling CFlat reads for a C++ template argument:
    // clang prints "T *" and "const T &" and writes "typename" before a dependent type, while CFlat
    // spells "T*", "const T&" and "W<T>.type". An integer expression ("(I + 1)") is left as written,
    // so CFlat refuses it with the message a non-pack alias gets.
    bool IsIntegerExpressionText(const std::string& text)
    {
        if (text.find_first_of("()+-/%!~^|?=") != std::string::npos) return true;
        return text.find("<<") != std::string::npos || text.find(">>") != std::string::npos
            || text.find("&&") != std::string::npos;
    }

    std::string CxxArgSpellingText(std::string text)
    {
        for (size_t at = 0; (at = text.find("typename ", at)) != std::string::npos;)
        {
            if (at == 0 || (std::isalnum((unsigned char)text[at - 1]) == 0 && text[at - 1] != '_'))
                text.erase(at, 9);
            else
                at += 9;
        }
        if (IsIntegerExpressionText(text)) return text;
        for (size_t at = 1; at < text.size(); ++at)
        {
            if (text[at - 1] == ' ' && (text[at] == '*' || text[at] == '&'))
                text.erase(--at, 1);
        }
        return text;
    }

    // True when a pattern argument uses the pack `name`: `name...`, `Box<name>...`, `T*...`,
    // a pattern nested in another one, or `sizeof...(name)`. Only a parameter pack can be so used.
    bool SpellsPackExpansion(const std::string& text, const std::string& name)
    {
        if (text.find("sizeof...(" + name + ")") != std::string::npos) return true;
        for (size_t at = 0; (at = text.find("...", at)) != std::string::npos; at += 3)
        {
            const size_t start = PackPatternStart(text, at, 0);
            if (start != std::string::npos
                && MentionsIdentifier(text.substr(start, at - start), name))
                return true;
        }
        return false;
    }

    // A whole top-level pattern argument that is `pattern...` where the pattern uses the pack
    // ("Box<T>...", "T*..."). Its elements are separate template arguments.
    bool IsTopLevelPackExpansion(const std::string& arg, const std::string& name)
    {
        if (arg.size() <= 3 || arg.compare(arg.size() - 3, 3, "...") != 0) return false;
        const size_t ellipsis = arg.size() - 3;
        const size_t start = PackPatternStart(arg, ellipsis, 0);
        return start != std::string::npos && start == arg.find_first_not_of(' ')
            && MentionsIdentifier(arg.substr(start, ellipsis - start), name);
    }

    // The pack expansions in `text` whose pattern uses `pack`, as [start, ellipsis) pairs in text
    // order. An expansion nested inside another is dropped: the outer one covers it.
    std::vector<std::pair<size_t, size_t>> PackExpansionSpans(const std::string& text,
                                                              const std::string& pack)
    {
        std::vector<std::pair<size_t, size_t>> spans;
        for (size_t at = 0; (at = text.find("...", at)) != std::string::npos; at += 3)
        {
            const size_t start = PackPatternStart(text, at, 0);
            if (start != std::string::npos
                && MentionsIdentifier(text.substr(start, at - start), pack))
                spans.emplace_back(start, at);
        }
        std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first < b.first : a.second > b.second;
        });
        std::vector<std::pair<size_t, size_t>> outer;
        size_t covered = 0;
        for (const auto& span : spans)
        {
            if (!outer.empty() && span.first < covered) continue;
            outer.push_back(span);
            covered = span.second + 3;
        }
        return outer;
    }

    // Expands every pack expansion in `text` whose pattern uses `pack`: one copy of the pattern
    // per element, joined by ", ". An expansion nested in another is expanded first, over every
    // element, and the outer pattern is then copied per element. sizeof...(pack) becomes the
    // element count. Other parameters are left for SubstituteAliasParams.
    std::string ExpandPackPattern(const std::string& text, const std::string& pack,
                                  const std::vector<std::string>& elements,
                                  const std::unordered_map<std::string, std::string>& binding)
    {
        std::string sized = text;
        const std::string sizeofText = "sizeof...(" + pack + ")";
        const std::string count = std::to_string(elements.size());
        for (size_t at = 0; (at = sized.find(sizeofText, at)) != std::string::npos;
             at += count.size())
            sized.replace(at, sizeofText.size(), count);
        std::string out;
        size_t pos = 0;
        for (const auto& [start, ellipsis] : PackExpansionSpans(sized, pack))
        {
            out += sized.substr(pos, start - pos);
            const std::string pattern = ExpandPackPattern(
                sized.substr(start, ellipsis - start), pack, elements, binding);
            for (size_t e = 0; e < elements.size(); ++e)
            {
                if (e > 0) out += ", ";
                auto local = binding;
                local[pack] = elements[e];
                out += CxxArgSpellingText(SubstituteAliasParams(pattern, local));
            }
            pos = ellipsis + 3;
        }
        out += sized.substr(pos);
        return out;
    }
}

bool LLVMBackend::ApplyCxxAliasPattern(std::string& base, std::vector<std::string>& args,
                                       std::string* error) const
{
        bool applied = false;
        const std::string originalBase = base;
        const std::vector<std::string> originalArgs = args;
        std::string originalAlias;
        bool hasExpressionPattern = false;
        // An alias whose pattern names another alias hops again; the bound is a cycle guard, a
        // header can chain aliases but not unboundedly.
        for (int hop = 0; hop < 8; ++hop)
        {
            const CxxAliasPattern* pattern = FindFirstVisibleScoped(cxxAliasPatterns_, base);
            if (pattern == nullptr || pattern->targetBase.empty()) break;
            if (originalAlias.empty())
            {
                originalAlias = pattern->alias;
                hasExpressionPattern = std::ranges::any_of(
                    pattern->expressionArgFlags, [](uint64_t flag) { return flag != 0; });
            }
            // A trailing pack accepts every remaining use-site argument, even when unused.
            const bool trailingPack = !pattern->params.empty()
                && !pattern->paramPackFlags.empty()
                && pattern->paramPackFlags.back() != 0;
            // Only an expanded pack contributes arguments to the alias target pattern.
            const bool packParam = trailingPack
                && std::ranges::any_of(pattern->args, [&](const std::string& patternArg) {
                       return SpellsPackExpansion(patternArg, pattern->params.back());
                   });
            const size_t fixedCount = trailingPack ? pattern->params.size() - 1 : pattern->params.size();
            for (size_t i = 0; args.empty() && i < fixedCount; ++i)
            {
                if (i < pattern->paramPackFlags.size() && pattern->paramPackFlags[i] != 0)
                    continue;
                const bool hasDefault = i < pattern->paramDefaults.size()
                    && !pattern->paramDefaults[i].empty();
                if (i < args.size() || hasDefault) continue;
                if (error != nullptr)
                    *error = std::format(
                        "the C++ alias template '{}' requires at least {} template argument(s), "
                        "but {} were given", pattern->alias, i + 1, args.size());
                return false;
            }
            if (!trailingPack && args.size() > pattern->params.size())
            {
                if (error != nullptr)
                    *error = std::format(
                        "the C++ alias template '{}' takes {} template argument(s), but {} were "
                        "given", pattern->alias, pattern->params.size(), args.size());
                return false;
            }
            // Use-site arguments bind positionally; the alias's OWN parameter defaults cover the
            // rest. A default may name an earlier parameter, so bind left to right.
            std::unordered_map<std::string, std::string> binding;
            for (size_t i = 0; i < fixedCount; ++i)
            {
                if (i < args.size()) { binding.emplace(pattern->params[i], args[i]); continue; }
                const std::string& fallback = i < pattern->paramDefaults.size()
                    ? pattern->paramDefaults[i] : std::string{};
                if (!fallback.empty())
                    binding.emplace(pattern->params[i], SubstituteAliasParams(fallback, binding));
            }
            // The pack's elements stay separate arguments; nested uses see them joined.
            std::vector<std::string> packArgs;
            if (packParam)
            {
                for (size_t i = fixedCount; i < args.size(); ++i) packArgs.push_back(args[i]);
                std::string joined;
                for (const std::string& element : packArgs)
                    joined += (joined.empty() ? "" : ", ") + element;
                binding.emplace(pattern->params.back(), joined);
            }
            auto isUnboundParam = [&](const std::string& text) {
                return binding.count(text) == 0
                    && std::find(pattern->params.begin(), pattern->params.end(), text)
                           != pattern->params.end();
            };
            // Truncation keeps the TARGET's defaults, so only bare unbound TRAILING pattern args may be
            // dropped; anything else would silently lose a pattern argument and is refused instead.
            size_t keep = pattern->args.size();
            std::string truncatedParam;
            for (size_t i = 0; i < pattern->args.size(); ++i)
            {
                const std::string& patternArg = pattern->args[i];
                if (isUnboundParam(patternArg))
                {
                    if (truncatedParam.empty()) { keep = i; truncatedParam = patternArg; }
                    continue;
                }
                const std::string substitutedArg = SubstituteAliasParams(patternArg, binding);
                std::string unbound;
                for (const std::string& param : pattern->params)
                    if (binding.count(param) == 0 && MentionsIdentifier(substitutedArg, param))
                        unbound = param;
                if (!unbound.empty())
                {
                    if (error != nullptr)
                        *error = std::format(
                            "the C++ alias template '{}' names its parameter '{}' inside the "
                            "template argument '{}', but the use site supplies no value for it "
                            "and it declares no default", pattern->alias, unbound, patternArg);
                    return false;
                }
                if (!truncatedParam.empty())
                {
                    if (error != nullptr)
                        *error = std::format(
                            "the C++ alias template '{}' still names the template argument '{}' "
                            "after its unsupplied parameter '{}', so the argument cannot be "
                            "dropped; supply a value for '{}'", pattern->alias, patternArg,
                            truncatedParam, truncatedParam);
                    return false;
                }
            }
            std::vector<std::string> substituted;
            for (size_t i = 0; i < keep; ++i)
            {
                const std::string& patternArg = pattern->args[i];
                if (packParam && patternArg == pattern->params.back() + "...")
                {
                    substituted.insert(substituted.end(), packArgs.begin(), packArgs.end());
                    continue;
                }
                // A top-level "Box<T>...": one template argument per pack element.
                if (packParam && IsTopLevelPackExpansion(patternArg, pattern->params.back()))
                {
                    const std::string piece = ExpandPackPattern(
                        patternArg.substr(0, patternArg.size() - 3), pattern->params.back(),
                        packArgs, binding);
                    for (const std::string& element : packArgs)
                    {
                        auto local = binding;
                        local[pattern->params.back()] = element;
                        substituted.push_back(CxxArgSpellingText(SubstituteAliasParams(piece, local)));
                    }
                    continue;
                }
                auto bound = binding.find(patternArg);
                if (bound != binding.end())
                {
                    substituted.push_back(bound->second);
                    continue;
                }
                if (!packParam)
                {
                    substituted.push_back(SubstituteAliasParams(patternArg, binding));
                    continue;
                }
                // Nested uses ("Pair<H, TypeList<Box<T>...>>", "sizeof...(T)") expand in text.
                substituted.push_back(CxxArgSpellingText(SubstituteAliasParams(
                    ExpandPackPattern(patternArg, pattern->params.back(), packArgs, binding),
                    binding)));
            }
            base = pattern->targetBase;
            args = std::move(substituted);
            applied = true;
        }
        if (applied && !originalArgs.empty() && hasExpressionPattern)
        {
            std::string key = base + "\x1f";
            for (const std::string& arg : args)
                key += std::to_string(arg.size()) + ":" + arg;
            std::string spelling = originalAlias.empty() ? originalBase : originalAlias;
            for (size_t pos = 0; (pos = spelling.find('.', pos)) != std::string::npos; pos += 2)
                spelling.replace(pos, 1, "::");
            spelling += "<";
            for (size_t i = 0; i < originalArgs.size(); ++i)
            {
                if (i != 0) spelling += ", ";
                std::string arg;
                if (CxxTemplateArgSpellingForCflatType(originalArgs[i], arg))
                    spelling += arg;
                else
                    spelling += originalArgs[i];
            }
            spelling += ">";
            cxxAliasUseSpellings_[std::move(key)] = std::move(spelling);
        }
        return applied;
    }

void LLVMBackend::ResolveGenericAliasSpelling(std::string& base, std::vector<std::string>& args,
                                              bool report) const
{
        std::string error;
        if (ApplyCxxAliasPattern(base, args, &error)) return;
        if (!error.empty())
        {
            // The pre-pass is opportunistic and never errors; the codegen copy of the same path
            // reports, so a refusal is never silent.
            if (report) LogError(error);
            return;
        }
        base = ResolveGenericBaseAlias(base);
        // R5: the spelled `unique<T>` over a C++ class IS std::unique_ptr<T>; the caller's C++
        // request path instantiates it. `unique<T, N>` (aligned) stays core.
        if (base == "unique" && args.size() == 1 && gts.coreGenericTemplates.count("unique") != 0
            && IsCxxUniquePtrPointee(args[0]))
        {
            if (ClassDeleteUnusable(ResolveTypeAlias(args[0])))
            {
                if (report) LogError(UnusableUniqueDeleteMessage(ResolveTypeAlias(args[0])));
                return;
            }
            base = "std.unique_ptr";
            args[0] = ResolveTypeAlias(args[0]);
        }
    }

bool LLVMBackend::IsNonGenericNamespaceTypeKey(const std::string& key) const
{
        if (IsCxxRecord(key) || IsCxxForeignTypeRegistered(key)) return false;
        // A declaration the name scan could not key (an `if const` arm) may be a template: not proven.
        if (gts.scannedGenericStructNamesUncertain.count(key) != 0) return false;
        return dataStructures.count(key) != 0 || interfaceTable.count(key) != 0
            || gts.scannedTypeNames.count(key) != 0 || gts.scannedEnumNames.count(key) != 0
            || enumBackingTypes.count(key) != 0 || ResolveTypeAlias(key) != key;
    }

bool LLVMBackend::IsGenericTemplateKey(const std::string& key) const
{
        return gts.genericStructTemplates.count(key) != 0
            || gts.genericClassTemplates.count(key) != 0
            || gts.genericInterfaceTemplates.count(key) != 0
            || gts.scannedGenericStructNames.count(key) != 0
            || gts.scannedGenericInterfaceNames.count(key) != 0;
    }

antlr4::ParserRuleContext* LLVMBackend::GetGenericTemplateDefinitionContext(const std::string& key) const
{
        if (auto it = gts.genericStructTemplates.find(key); it != gts.genericStructTemplates.end())
            return it->second;
        if (auto it = gts.genericClassTemplates.find(key); it != gts.genericClassTemplates.end())
            return it->second;
        if (auto it = gts.genericInterfaceTemplates.find(key); it != gts.genericInterfaceTemplates.end())
            return it->second;
        return nullptr;
    }

std::string LLVMBackend::ResolveGenericTemplateBase(const std::string& base) const
{
        if (base.empty()) return base;
        // A dotted spelling is prefixed too: "Inner.Box" names "Outer.Inner.Box" from `namespace
        // Outer`. The first component also hops a namespace alias, so `using IN = Outer.Inner;`
        // makes `IN.GBox<int>` name the canonical template key the way it already does for structs.
        const ScopedLookupOptions opts{ .PrefixDottedNames = true, .ResolveFirstComponentAlias = true };
        std::string key = FirstVisibleScopedKey(base,
            [this](const std::string& c) { return IsGenericTemplateKey(c); }, opts);
        return key.empty() ? base : key;
    }

bool LLVMBackend::AnyGenericTypeTemplateNamed(const std::string& spelledBase) const
{
        if (spelledBase.empty()) return false;
        if (IsGenericTemplateKey(spelledBase)) return true;
        if (IsGenericTemplateKey(ResolveGenericTemplateBase(spelledBase))) return true;
        if (IsGenericBaseAlias(spelledBase)) return true;
        if (gts.scannedGenericStructNamesUncertain.count(spelledBase) != 0) return true;
        const ScopedLookupOptions uncertainOpts{ .PrefixDottedNames = true,
                                                 .ResolveFirstComponentAlias = false };
        if (!FirstVisibleScopedKey(spelledBase, [this](const std::string& c) {
                return gts.scannedGenericStructNamesUncertain.count(c) != 0; }, uncertainOpts).empty())
            return true;
        // An imported winmd generic is a real template built elsewhere; keep whatever the shell
        // sites did with it rather than turning a Windows-only spelling into `unknown type`.
        if (IsWinrtGenericBase(spelledBase) || IsWinrtFullName(spelledBase)) return true;
        // A bare spelling whose only evidence is that it matches the LAST DOTTED SEGMENT of some
        // namespaced key is NOT accepted: the name is declared nowhere the use site can see it.
        // The enclosing-namespace walk above (ResolveGenericTemplateBase) is what makes a bare
        // spelling legal from inside the declaring namespace or a nested one; from a sibling
        // namespace or file scope the working spellings are `NS.Box<int>` and a `using` alias.
        return false;
    }

bool LLVMBackend::IsGenericFunctionKeyInNamespace(const std::string& key, const std::string& ns) const
{
        auto matchesNamespace = [&](const std::string& candidateKey) {
            auto it = gts.genericTemplateNamespace.find(candidateKey);
            return it != gts.genericTemplateNamespace.end() && it->second == ns;
        };
        if (gts.genericFunctionTemplates.count(key) != 0)
            return matchesNamespace(key);
        const size_t separator = key.rfind('\x1f');
        if (separator == std::string::npos) return false;
        const std::string baseName = key.substr(0, separator);
        auto templates = gts.genericFunctionTemplates.find(baseName);
        if (templates == gts.genericFunctionTemplates.end()) return false;
        for (size_t index = 0; index < templates->second.size(); ++index)
            if (GenericTemplateState::GenericFunctionCandidateKey(baseName, index) == key)
                return matchesNamespace(key);
        return false;
    }

std::string LLVMBackend::ResolveGenericFunctionBase(const std::string& base) const
{
        if (base.empty() || currentNamespace_.empty()) return base;
        // The predicate reads the candidate's own namespace prefix: only a template DECLARED in
        // that namespace answers, so a struct method key of the same shape never does.
        std::string key = FirstVisibleScopedKey(base, [this](const std::string& c) {
            auto dot = c.rfind('.');
            if (dot == std::string::npos) return false;
            return IsGenericFunctionKeyInNamespace(c, c.substr(0, dot));
        }, ScopedLookupOptions{ .PrefixDottedNames = true,
                                .ResolveFirstComponentAlias = false });
        return key.empty() ? base : key;
    }

bool LLVMBackend::IsTypeArgTypeKey(const std::string& key) const
{
        if (ResolveTypeAlias(key) != key)
            return true;
        return dataStructures.count(key) != 0
            || HasInterface(key)
            || gts.scannedTypeNames.count(key) != 0;
    }

std::string LLVMBackend::ResolveTypeArgBaseName(const std::string& base) const
{
        if (base.empty() || currentNamespace_.empty()) return base;
        auto isTypeArg = [this](const std::string& c) { return IsTypeArgTypeKey(c); };
        std::string key = FirstVisibleScopedKey(base, isTypeArg,
            ScopedLookupOptions{ .PrefixDottedNames = true,
                                 .ResolveFirstComponentAlias = false });
        return key.empty() ? base : key;
    }

bool LLVMBackend::IsWinrtGenericTemplate(const std::string& fullName) const
{
        return winrtGenericTemplates_.count(fullName) != 0;
    }

bool LLVMBackend::IsWinrtGenericBase(const std::string& fullName) const
{
        if (IsWinrtGenericTemplate(fullName)) return true;
        for (const auto& d : winrtConsumedModel_.delegates)
            if (d.fullName == fullName) return !d.genericParams.empty();
        return false;
    }

std::string LLVMBackend::FindUuidAnnotationResolving(const std::string& name) const
{
        std::string cur = name;
        for (int guard = 0; guard < 8; ++guard)
        {
            if (std::string u = GetTypeAnnotationArg(cur, "uuid"); !u.empty()) return u;
            std::string next = ResolveTypeAlias(cur);
            if (next == cur) break;
            cur = next;
        }
        return std::string{};
    }

bool LLVMBackend::IsGenericInterfaceTemplateName(const std::string& name) const
{
        if (gts.genericStructTemplates.count(name) != 0
            || gts.genericClassTemplates.count(name) != 0
            || gts.scannedGenericStructNames.count(name) != 0)
            return false;
        return gts.genericInterfaceTemplates.count(name) != 0
            || gts.scannedGenericInterfaceNames.count(name) != 0;
    }

void LLVMBackend::RevokeGenericInterfaceInstances(const std::string& base)
{
        if (gts.genericInterfaceInstances.empty()) return;
        for (auto it = gts.genericInterfaceInstances.begin(); it != gts.genericInterfaceInstances.end(); )
        {
            if (MangledBase(*it) == base) it = gts.genericInterfaceInstances.erase(it);
            else ++it;
        }
    }

bool LLVMBackend::IsInterfaceType(const std::string& name) const
{
        return HasInterface(name);
    }

// The kind is known from the moment an instance is queued; its methods (FindInterface) only once it is built.
bool LLVMBackend::HasInterface(const std::string& name) const
{
        if (FindInterface(name) != nullptr) return true;
        if (interfaceKinds_.empty()) return false;
        return interfaceKinds_.contains(name)
            || (!IsUnaliasedBareName(name) && interfaceKinds_.contains(ResolveTypeAlias(name)));
    }

// A bare name at file scope that no alias can rewrite resolves to itself: every scoped
// lookup is root-only there and ResolveQualifiedName returns it unchanged.
bool LLVMBackend::IsUnaliasedBareName(const std::string& name) const
{
        return currentNamespace_.empty() && name.find('.') == std::string::npos
            && !typeAliasLeafNames_.contains(name)
            && (cxxLazyGlobalTypedefs_.empty() || cxxLazyGlobalTypedefs_.count(name) == 0)
            && std::none_of(aliasScopeStack_.begin(), aliasScopeStack_.end(),
                   [&](const auto& frame) { return frame.typeAliases.count(name) != 0; });
}

const std::vector<LLVMBackend::InterfaceMethod>* LLVMBackend::FindInterface(const std::string& name) const
{
        if (IsUnaliasedBareName(name))
        {
            auto it = interfaceTable.find(name);
            return it == interfaceTable.end() ? nullptr : &it->second;
        }
        std::string resolved = ResolveInterfaceName(name);
        auto it = interfaceTable.find(resolved);
        return it == interfaceTable.end() ? nullptr : &it->second;
    }

bool LLVMBackend::HasInterfaceMethod(const std::string& ifaceName, const std::string& methodName) const
{
        const auto* methods = FindInterface(ifaceName);
        if (methods == nullptr) return false;
        for (const auto& m : *methods)
            if (m.Name == methodName) return true;
        return false;
    }

size_t LLVMBackend::CountInterfaceMethods(const std::string& ifaceName,
                                          const std::string& methodName) const
{
        const auto* methods = FindInterface(ifaceName);
        if (methods == nullptr) return 0;
        size_t count = 0;
        for (const auto& m : *methods)
            if (m.Name == methodName) ++count;
        return count;
    }

const LLVMBackend::InterfaceMethod* LLVMBackend::FindInterfaceMethod(const std::string& ifaceName,
                                               const std::string& methodName,
                                               size_t argCount) const
{
        const auto* methods = FindInterface(ifaceName);
        if (methods == nullptr) return nullptr;
        const InterfaceMethod* firstByName = nullptr;
        for (const auto& m : *methods)
        {
            if (m.Name != methodName) continue;
            if (firstByName == nullptr) firstByName = &m;
            if (argCount != (size_t)-1 && m.Parameters.size() == argCount) return &m;
        }
        return firstByName;
    }

const std::vector<LLVMBackend::TypeAndValue>* LLVMBackend::GetInterfaceMethodParams(const std::string& ifaceName,
                                                             const std::string& methodName,
                                                             size_t argCount) const
{
        const InterfaceMethod* m = FindInterfaceMethod(ifaceName, methodName, argCount);
        return m != nullptr ? &m->Parameters : nullptr;
    }

const LLVMBackend::TypeAndValue* LLVMBackend::GetInterfaceMethodReturnType(const std::string& ifaceName,
                                                    const std::string& methodName) const
{
        const auto* methods = FindInterface(ifaceName);
        if (methods == nullptr) return nullptr;
        for (const auto& m : *methods)
            if (m.Name == methodName) return &m.ReturnType;
        return nullptr;
    }

llvm::StructType* LLVMBackend::GetFatPtrType() const
{
        const char* fatPtrName = "__iface_fat_ptr";
        if (auto* existing = llvm::StructType::getTypeByName(*context, fatPtrName))
            return existing;
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        return llvm::StructType::create(*context, { ptrTy, ptrTy }, fatPtrName);
    }

llvm::StructType* LLVMBackend::GetClosureFatPtrType() const
{
        const char* name = "__closure_fat_ptr";
        if (auto* existing = llvm::StructType::getTypeByName(*context, name)) return existing;
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        return llvm::StructType::create(*context, { ptrTy, ptrTy }, name);
    }

llvm::Function* LLVMBackend::GetOrCreateFunctionShim(llvm::Function* original)
{
        std::string shimName = "__shim_" + original->getName().str();
        if (auto* existing = module->getFunction(shimName)) return existing;

        auto* origTy  = original->getFunctionType();
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        const auto* symbol = FindSymbolForFunction(original);
        const AbiRecipe* abiRecipe = symbol != nullptr && symbol->Recipe.hasLowering
            ? &symbol->Recipe : nullptr;
        const bool returnCarriesRawArrayCount = symbol != nullptr
            && ReturnCarriesRawArrayCount(symbol->ReturnType);

        std::vector<llvm::Type*> shimParamTypes;
        for (unsigned i = 0; i < origTy->getNumParams(); ++i)
        {
            if (returnCarriesRawArrayCount && i + 1 == origTy->getNumParams()) continue;
            shimParamTypes.push_back(origTy->getParamType(i));
        }
        shimParamTypes.push_back(i8PtrTy); // env (ignored)
        if (returnCarriesRawArrayCount)
            shimParamTypes.push_back(origTy->getParamType(origTy->getNumParams() - 1));

        auto* shimTy = llvm::FunctionType::get(origTy->getReturnType(), shimParamTypes, false);
        auto* shim   = llvm::Function::Create(shimTy, llvm::Function::InternalLinkage, shimName, module.get());
        if (abiRecipe != nullptr)
            ApplyAbiAttributes(shim, *abiRecipe);

        auto* entry = llvm::BasicBlock::Create(*context, "entry", shim);
        llvm::IRBuilder<> b(entry);

        // Forward every param except the trailing env to the original.
        std::vector<llvm::Value*> callArgs;
        const unsigned originalParamCount = origTy->getNumParams();
        for (unsigned i = 0; i < originalParamCount; ++i)
        {
            if (returnCarriesRawArrayCount && i + 1 == originalParamCount) continue;
            callArgs.push_back(shim->getArg(i));
        }
        if (returnCarriesRawArrayCount)
            callArgs.push_back(shim->getArg(originalParamCount));

        if (origTy->getReturnType()->isVoidTy())
        {
            auto* call = b.CreateCall(origTy, original, callArgs);
            if (abiRecipe != nullptr)
                ApplyAbiCallAttributes(call, *abiRecipe);
            b.CreateRetVoid();
        }
        else
        {
            auto* call = b.CreateCall(origTy, original, callArgs);
            if (abiRecipe != nullptr)
                ApplyAbiCallAttributes(call, *abiRecipe);
            b.CreateRet(call);
        }
        return shim;
    }

llvm::Function* LLVMBackend::GetOrCreateThinCallableAdapter(llvm::Function* target,
        const TypeAndValue& slotSig, size_t targetParamCount, bool targetHasEnv)
{
        if (target == nullptr) return nullptr;
        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(slotSig, ret, params);
        if (!ReturnCarriesRawArrayCount(ret) || targetParamCount > params.size()) return nullptr;

        auto* wrapperType = GetFunctionType(ret, params, false, false);
        if (wrapperType->getReturnType() != target->getReturnType()) return nullptr;

        std::string name = "__cflat_thin_adapter_" + target->getName().str() + "_"
            + std::to_string(targetParamCount) + (targetHasEnv ? "_env_" : "_")
            + FuncPtrSpellingOf(slotSig);
        for (char& ch : name)
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '$') ch = '_';
        if (auto* existing = module->getFunction(name))
            return existing->getFunctionType() == wrapperType ? existing : nullptr;

        auto* wrapper = llvm::Function::Create(wrapperType, llvm::GlobalValue::InternalLinkage,
                                               name, module.get());
        auto* entry = llvm::BasicBlock::Create(*context, "entry", wrapper);
        llvm::IRBuilder<> b(entry);

        std::vector<unsigned> valueArgs(params.size());
        std::vector<unsigned> countArgs(params.size(), UINT_MAX);
        unsigned wrapperArg = 0;
        for (size_t i = 0; i < params.size(); ++i)
        {
            valueArgs[i] = wrapperArg++;
            if (ParameterCarriesRawArrayCount(params[i]))
                countArgs[i] = wrapperArg++;
        }
        const unsigned returnCountArg = wrapperArg;
        if (ReturnCarriesRawArrayCount(ret)) ++wrapperArg;
        if (wrapperArg != wrapper->arg_size())
        {
            wrapper->eraseFromParent();
            return nullptr;
        }

        std::vector<llvm::Value*> callArgs;
        for (size_t i = 0; i < targetParamCount; ++i)
        {
            callArgs.push_back(wrapper->getArg(valueArgs[i]));
            if (countArgs[i] != UINT_MAX)
                callArgs.push_back(wrapper->getArg(countArgs[i]));
        }
        if (targetHasEnv)
        {
            if (callArgs.size() >= target->arg_size())
            {
                wrapper->eraseFromParent();
                return nullptr;
            }
            auto* envType = target->getFunctionType()->getParamType(callArgs.size());
            auto* envPtrType = llvm::dyn_cast<llvm::PointerType>(envType);
            if (envPtrType == nullptr)
            {
                wrapper->eraseFromParent();
                return nullptr;
            }
            callArgs.push_back(llvm::ConstantPointerNull::get(envPtrType));
        }
        if (ReturnCarriesRawArrayCount(ret))
            callArgs.push_back(wrapper->getArg(returnCountArg));

        if (callArgs.size() != target->arg_size())
        {
            wrapper->eraseFromParent();
            return nullptr;
        }
        for (size_t i = 0; i < callArgs.size(); ++i)
            if (callArgs[i]->getType() != target->getFunctionType()->getParamType(i))
            {
                wrapper->eraseFromParent();
                return nullptr;
            }

        auto* call = b.CreateCall(target->getFunctionType(), target, callArgs);
        if (call->getType()->isVoidTy()) b.CreateRetVoid();
        else b.CreateRet(call);
        return wrapper;
    }

llvm::Function* LLVMBackend::GetOrCreateCFuncPtrThunk(llvm::FunctionType* cFnTy,
                                                      const AbiRecipe* abiRecipe,
                                                      bool returnCarriesRawArrayCount)
{
        // Build a stable signature key (mangled function type) so we share thunks across
        // identical signatures (e.g. multiple `int(int,int)` callbacks).
        std::string key;
        llvm::raw_string_ostream os(key);
        os << "__c_fnptr_thunk_";
        cFnTy->getReturnType()->print(os);
        for (auto* pt : cFnTy->params()) { os << "_"; pt->print(os); }
        os.flush();
        // LLVM may emit punctuation; sanitize to identifier-friendly chars.
        for (char& c : key) if (!std::isalnum((unsigned char)c)) c = '_';

        if (auto* existing = module->getFunction(key))
        {
            if (abiRecipe != nullptr)
                ApplyAbiAttributes(existing, *abiRecipe);
            return existing;
        }

        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Type*> thunkParams;
        const unsigned cFnParamCount = cFnTy->getNumParams();
        for (unsigned i = 0; i < cFnParamCount; ++i)
        {
            if (returnCarriesRawArrayCount && i + 1 == cFnParamCount) continue;
            thunkParams.push_back(cFnTy->getParamType(i));
        }
        thunkParams.push_back(i8PtrTy); // env carries the real C fn ptr at runtime
        if (returnCarriesRawArrayCount)
            thunkParams.push_back(cFnTy->getParamType(cFnParamCount - 1));
        auto* thunkTy = llvm::FunctionType::get(cFnTy->getReturnType(), thunkParams, false);

        auto* thunk = llvm::Function::Create(thunkTy, llvm::Function::InternalLinkage, key, *module);
        if (abiRecipe != nullptr)
            ApplyAbiAttributes(thunk, *abiRecipe);

        auto* entry = llvm::BasicBlock::Create(*context, "entry", thunk);
        llvm::IRBuilder<> b(entry);
        const unsigned envIndex = returnCarriesRawArrayCount
            ? cFnParamCount - 1 : cFnParamCount;
        auto* envArg = thunk->getArg(envIndex);
        auto* fnPtr  = b.CreateBitCast(envArg, cflat_llvm::PointerTo(cFnTy), "cfn");
        std::vector<llvm::Value*> callArgs;
        for (unsigned i = 0; i < cFnParamCount; ++i)
        {
            if (returnCarriesRawArrayCount && i + 1 == cFnParamCount) continue;
            callArgs.push_back(thunk->getArg(i));
        }
        if (returnCarriesRawArrayCount)
            callArgs.push_back(thunk->getArg(cFnParamCount + 1));
        if (cFnTy->getReturnType()->isVoidTy())
        {
            auto* call = b.CreateCall(cFnTy, fnPtr, callArgs);
            if (abiRecipe != nullptr)
                ApplyAbiCallAttributes(call, *abiRecipe);
            b.CreateRetVoid();
        }
        else
        {
            auto* call = b.CreateCall(cFnTy, fnPtr, callArgs);
            if (abiRecipe != nullptr)
                ApplyAbiCallAttributes(call, *abiRecipe);
            b.CreateRet(call);
        }
        return thunk;
    }

void LLVMBackend::UnpackFuncPtrSignature(const TypeAndValue& fpTV, TypeAndValue& ret,
                                         std::vector<TypeAndValue>& params) const
{
        ret = TypeAndValue{};
        ret.TypeName = fpTV.Rare.get().FuncPtrReturnTypeName;
        ret.Pointer = fpTV.FuncPtrReturnPointer;
        ret.PointerDepth = fpTV.FuncPtrReturnPointerDepth;
        ret.ElemPointer = ret.PointerDepth >= 2;
        ret.IsMove = fpTV.FuncPtrReturnOwned;
        ret.IsAlias = fpTV.FuncPtrReturnAlias;
        if (fpTV.Rare.engaged() || ret.Rare.engaged())
            ret.Rare.mut().FuncPtrReturnAliasSpelling = fpTV.Rare.get().FuncPtrReturnAliasSpelling;
        ret.FuncPtrReturnHasStrippedInnerDimensions =
            fpTV.FuncPtrReturnHasStrippedInnerDimensions;

        params.clear();
        params.reserve(fpTV.Rare.get().FuncPtrParams.size());
        for (const auto& p : fpTV.Rare.get().FuncPtrParams)
        {
            TypeAndValue tv;
            tv.TypeName = p.TypeName;
            tv.Pointer = p.Pointer;
            tv.ElemPointer = p.PointerDepth >= 2;
            tv.PointerDepth = p.PointerDepth;
            tv.AllocAlignValue = p.AllocAlignValue;
            tv.IsMove = p.IsMove;
            tv.IsOwningSink = p.IsOwningSink;
            tv.IsConsumeInferredSink = p.IsConsumeInferredSink;
            tv.IsReturnInferredSink = p.IsReturnInferredSink;
            tv.IsWriteInferredSink = p.IsWriteInferredSink;
            tv.IsRvalueRef = p.IsRvalueRef;
            tv.IsAlias = p.IsAlias;
            tv.IsCxxRefToPointer = p.IsCxxRefToPointer;
            if (p.ConstMask >= 0) tv.ConstMask = static_cast<uint32_t>(p.ConstMask);
            if (p.IsCxxRefToPointer)
                tv.CxxRefLevel = static_cast<int8_t>(p.PointerDepth);
            else if ((p.IsAlias || p.IsRvalueRef) && IsCxxRecord(p.TypeName))
                tv.MarkCxxRef();
            params.push_back(std::move(tv));
        }
    }

llvm::Function* LLVMBackend::GetOrCreateCAbiFunctionThunk(const FunctionSymbol& symbol,
                                                          const TypeAndValue& fpTV)
{
        std::string key = "__cflat_abi_fnptr_" + symbol.Function->getName().str();
        for (char& c : key)
            if (!std::isalnum((unsigned char)c)) c = '_';
        if (auto it = cAbiFunctionThunkCache_.find(key); it != cAbiFunctionThunkCache_.end())
            return it->second;

        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(fpTV, ret, params);
        const bool cxxSretReturn = !ret.Pointer && !ret.IsAlias
            && !ret.IsArrayView && ReturnsViaSretAbi(ret.TypeName);
        const AbiRecipe& recipe = symbol.Recipe;
        auto* naturalTy = cxxSretReturn
            ? BuildExternFunctionType(ret, params, false, recipe)
            : GetFunctionType(ret, params, false, false);
        auto* thunk = llvm::Function::Create(
            naturalTy, llvm::Function::InternalLinkage, key, *module);
        if (cxxSretReturn && recipe.retSlot.kind == AbiSlot::SRetReturn)
            ApplyAbiAttributes(thunk, recipe);
        cAbiFunctionThunkCache_[key] = thunk;

        auto* entry = llvm::BasicBlock::Create(*context, "entry", thunk);
        llvm::IRBuilderBase::InsertPointGuard builderIPGuard(*builder);
        llvm::IRBuilderBase::OperandBundlesGuard builderOBGuard(*builder);
        // The thunk is its own function: no caller debug location, no caller funclet bundle.
        builder->setDefaultOperandBundles({});
        builder->SetInsertPoint(entry);
        builder->SetCurrentDebugLocation(llvm::DebugLoc());
        auto& b = *builder;
        std::vector<llvm::Value*> loweredArgs;
        unsigned sourceArg = 0;
        llvm::AllocaInst* sretSlot = nullptr;
        llvm::Value* incomingSret = nullptr;
        if (recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            if (cxxSretReturn)
            {
                const unsigned sretIndex = SRetArgIndex(recipe);
                incomingSret = thunk->getArg(sretIndex);
                if (sretIndex == 0) ++sourceArg;
            }
            else
            {
                auto* slot = b.CreateAlloca(recipe.retSlot.structTy, nullptr, "sret");
                RaiseAllocaAlignment(slot, (GetEffectiveAlignmentForType(
                    llvm::cast<llvm::StructType>(recipe.retSlot.structTy)->getName().str(),
                    recipe.retSlot.structTy)));
                sretSlot = slot;
                loweredArgs.push_back(sretSlot);
            }
        }

        for (size_t i = 0; i < recipe.paramSlots.size(); ++i)
        {
            if (cxxSretReturn && i == 1 && SRetArgIndex(recipe) == 1) ++sourceArg;
            llvm::Value* value = thunk->getArg(sourceArg++);
            if (i < params.size() && ParameterCarriesRawArrayCount(params[i])) ++sourceArg;
            const AbiSlot& slot = recipe.paramSlots[i];
            if (slot.kind == AbiSlot::Direct)
                loweredArgs.push_back(value);
            else if (slot.kind == AbiSlot::ByVal)
            {
                auto* copy = b.CreateAlloca(slot.structTy, nullptr, "abi.byval");
                RaiseAllocaAlignment(copy, (GetEffectiveAlignmentForType(
                    llvm::cast<llvm::StructType>(slot.structTy)->getName().str(), slot.structTy)));
                b.CreateStore(value, copy);
                loweredArgs.push_back(copy);
            }
            else if (slot.kind == AbiSlot::CoercePair)
            {
                auto* pairTy = llvm::StructType::get(*context, { slot.coerceTy, slot.coerceTy2 });
                auto* copy = AllocaForCoerce(slot.structTy, pairTy, slot.align, "abi.coerce");
                b.CreateStore(value, copy);
                auto* pairPtr = b.CreateBitCast(copy, cflat_llvm::PointerTo(pairTy));
                auto* pair = b.CreateLoad(pairTy, pairPtr);
                loweredArgs.push_back(b.CreateExtractValue(pair, { 0u }));
                loweredArgs.push_back(b.CreateExtractValue(pair, { 1u }));
            }
            else
            {
                auto* copy = AllocaForCoerce(slot.structTy, slot.coerceTy,
                                             slot.align, "abi.coerce");
                b.CreateStore(value, copy);
                auto* coercePtr = b.CreateBitCast(copy, cflat_llvm::PointerTo(slot.coerceTy));
                loweredArgs.push_back(b.CreateLoad(slot.coerceTy, coercePtr));
            }
        }

        if (cxxSretReturn)
            loweredArgs.insert(loweredArgs.begin() + SRetArgIndex(recipe), incomingSret);

        auto* call = b.CreateCall(symbol.Function->getFunctionType(), symbol.Function, loweredArgs);
        ApplyAbiCallAttributes(call, recipe);
        if (cxxSretReturn)
            b.CreateRetVoid();
        else if (recipe.retSlot.kind == AbiSlot::Direct)
            b.CreateRet(call);
        else if (sretSlot != nullptr)
            b.CreateRet(b.CreateLoad(recipe.retSlot.structTy, sretSlot));
        else
        {
            auto* resultSlot = AllocaForCoerce(recipe.retSlot.structTy, call->getType(),
                                               recipe.retSlot.align, "abi.ret");
            auto* resultPtr = b.CreateBitCast(resultSlot, cflat_llvm::PointerTo(call->getType()));
            b.CreateStore(call, resultPtr);
            b.CreateRet(b.CreateLoad(recipe.retSlot.structTy, resultSlot));
        }
        return thunk;
    }

llvm::Function* LLVMBackend::GetOrCreateReverseAbiFunctionThunk(
    llvm::Function* original, const CxxFunctionPointerAbiPlan& plan,
    const std::string& stableName, bool externalLinkage, bool passNullEnv)
{
        // passNullEnv: a non-capturing closure body carries a trailing env parameter; the thin
        // C pointer has none, so the thunk hands the body a null env.
        std::string key = stableName.empty()
            ? "__cflat_reverse_abi_" + original->getName().str() + "_"
                + CAbiSignatureKey(plan.ret, plan.params) + (passNullEnv ? "_env" : "")
            : stableName;
        auto* loweredTy = BuildExternFunctionType(plan.ret, plan.params, false, plan.recipe);
        for (char& c : key)
            if (!std::isalnum((unsigned char)c) && c != '_' && c != '$') c = '_';
        llvm::Function* thunk = module->getFunction(key);
        if (thunk != nullptr)
        {
            if (!thunk->isDeclaration())
            {
                if (thunk->getFunctionType() != loweredTy)
                {
                    LogErrorMessage("reverse ABI thunk key '{}' names a different signature", { key });
                    return nullptr;   // unreachable: LogError above does not return
                }
                return thunk;
            }
            if (thunk->getFunctionType() != loweredTy)
            {
                LogErrorMessage("reverse ABI thunk declaration has a mismatched function type");
                return nullptr;
            }
        }
        else
        {
            thunk = llvm::Function::Create(loweredTy,
                                           externalLinkage ? llvm::Function::ExternalLinkage
                                                           : llvm::Function::InternalLinkage,
                                           key, *module);
        }
        if (const std::string slot = CxxRefusedCallbackClass(plan.ret, plan.params); !slot.empty())
            cxxUnplannedCallbackThunks_[thunk] = slot;
        // A C++ exception thrown by the CFlat body must unwind through the thunk to a C++ catch.
        thunk->setUWTableKind(llvm::UWTableKind::Default);
        ApplyAbiAttributes(thunk, plan.recipe);
        ApplyNarrowIntExtAttrs(thunk, plan.ret, plan.params, &plan.recipe);

        auto* entry = llvm::BasicBlock::Create(*context, "entry", thunk);
        auto savedIP = builder->saveIP();
        builder->SetInsertPoint(entry);
        auto& b = *builder;
        std::vector<llvm::Value*> naturalArgs;
        naturalArgs.reserve(plan.params.size());
        unsigned loweredIndex = 0;
        llvm::Value* sret = nullptr;
        const bool cxxSretReturn = plan.recipe.retSlot.kind == AbiSlot::SRetReturn
            && !plan.ret.Pointer && !plan.ret.IsAlias
            && ReturnsViaInPlaceSret(plan.ret.TypeName);
        if (plan.recipe.retSlot.kind == AbiSlot::SRetReturn)
        {
            const unsigned sretIndex = SRetArgIndex(plan.recipe);
            sret = thunk->getArg(sretIndex);
            if (sretIndex == 0) ++loweredIndex;
        }

        auto abiPieces = [&](const AbiSlot& slot) {
            std::vector<std::pair<llvm::Type*, uint64_t>> pieces;
            if (slot.kind == AbiSlot::CoerceToInt)
                pieces.emplace_back(slot.coerceTy, 0);
            else if (slot.kind == AbiSlot::CoercePair)
            {
                pieces.emplace_back(slot.coerceTy, 0);
                pieces.emplace_back(slot.coerceTy2, 8);
            }
            else if (slot.kind == AbiSlot::CoerceFlat)
            {
                const llvm::StructLayout* layout = module->getDataLayout()
                    .getStructLayout(slot.coerceStructTy);
                for (unsigned e = 0; e < slot.coerceStructTy->getNumElements(); ++e)
                    pieces.emplace_back(slot.coerceStructTy->getElementType(e),
                                        layout->getElementOffset(e));
            }
            return pieces;
        };

        // CFlat returns this class through a natural sret slot (index 0) that C++ may not use
        // (trivial_abi returns in a register): a temporary takes that slot, params shift by one.
        const bool naturalSretTemp = !cxxSretReturn
            && original->getReturnType()->isVoidTy()
            && original->hasParamAttribute(0, llvm::Attribute::StructRet);
        llvm::Type* naturalSretTy = naturalSretTemp ? original->getParamStructRetType(0) : nullptr;
        if (naturalSretTemp && naturalSretTy == nullptr)
        {
            LogError("callback return of this class has no hidden result slot to lower");
            builder->restoreIP(savedIP);
            return nullptr;
        }
        // The temporary takes the natural sret slot at argument 0, at the C++ alignment of the class.
        auto naturalSretSlot = [&]() {
            auto* slot = b.CreateAlloca(naturalSretTy, nullptr, "callback.natret");
            RaiseAllocaAlignment(slot, GetEffectiveAlignmentForType(plan.ret.TypeName, naturalSretTy));
            naturalArgs.insert(naturalArgs.begin(), slot);
            return slot;
        };
        for (size_t i = 0; i < plan.params.size(); ++i)
        {
            if (cxxSretReturn && i == 1 && SRetArgIndex(plan.recipe) == 1) ++loweredIndex;
            const AbiSlot& slot = plan.recipe.paramSlots[i];
            const CxxClassInfo* slotClass = slot.kind == AbiSlot::Ignore
                ? GetCxxClassInfo(plan.params[i].TypeName) : nullptr;
            if (slot.kind == AbiSlot::Ignore && (slotClass == nullptr || !slotClass->isEmptyRecord))
            {
                LogError("callback parameter has an ABI slot omitted by the natural C++ "
                         "signature; this callback shape is not supported");
                return nullptr;
            }
            const size_t naturalParamIndex = naturalArgs.size()
                + (cxxSretReturn && SRetArgIndex(plan.recipe) <= naturalArgs.size() ? 1 : 0)
                + (naturalSretTemp ? 1 : 0);
            if (naturalParamIndex >= original->arg_size())
            {
                LogError("reverse ABI thunk parameter does not match its natural "
                         "function signature");
                return nullptr;
            }
            const bool naturalParamIsPointer = original->getFunctionType()->getParamType(
                static_cast<unsigned>(naturalParamIndex))->isPointerTy();
            llvm::Value* value = nullptr;
            if (slot.kind == AbiSlot::Ignore)
            {
                // An empty class has no register: the natural body still gets an object of its own.
                auto eit = dataStructures.find(plan.params[i].TypeName);
                if (eit == dataStructures.end() || eit->second.StructType == nullptr)
                {
                    LogError("callback parameter of an empty C++ class has no CFlat layout");
                    return nullptr;
                }
                value = naturalParamIsPointer
                    ? static_cast<llvm::Value*>(b.CreateAlloca(eit->second.StructType, nullptr, "callback.empty"))
                    : static_cast<llvm::Value*>(llvm::UndefValue::get(
                          original->getFunctionType()->getParamType(static_cast<unsigned>(naturalParamIndex))));
            }
            else if (slot.kind == AbiSlot::Direct)
            {
                value = thunk->getArg(loweredIndex++);
                // A [cpp] override wrapper binds a trivially copyable by-value class by reference;
                // the body takes it as a value, so read the wrapper's own parameter.
                auto* naturalParamTy = original->getFunctionType()->getParamType(
                    static_cast<unsigned>(naturalParamIndex));
                if (value->getType()->isPointerTy() && !naturalParamIsPointer
                    && naturalParamTy->isStructTy())
                    value = b.CreateLoad(naturalParamTy, value, "callback.byref");
                // An in-place param: the body borrows the address of a slot holding the by-value arg
                // (the C caller's copy; the CFlat caller keeps and destroys its own slot).
                if (naturalParamIsPointer && !value->getType()->isPointerTy())
                {
                    auto* inPlaceSlot = b.CreateAlloca(value->getType(), nullptr, "callback.inplace");
                    if (value->getType()->isStructTy())
                        RaiseAllocaAlignment(inPlaceSlot, GetEffectiveAlignmentForType(
                            plan.params[i].TypeName, value->getType()));
                    b.CreateStore(value, inPlaceSlot);
                    value = inPlaceSlot;
                }
            }
            else if (slot.kind == AbiSlot::ByVal)
            {
                auto* incoming = thunk->getArg(loweredIndex++);
                // Preserve the CFlat caller-owned slot when its natural parameter ABI is indirect.
                if (naturalParamIsPointer)
                    value = incoming;
                else
                    value = b.CreateLoad(slot.structTy, incoming, "callback.byval");
            }
            else
            {
                auto pieces = abiPieces(slot);
                llvm::Type* holderTy = slot.coerceTy;
                if (slot.kind == AbiSlot::CoercePair)
                    holderTy = slot.structTy;
                else if (slot.kind == AbiSlot::CoerceFlat)
                    holderTy = slot.coerceStructTy;
                auto* storage = AllocaForCoerce(slot.structTy, holderTy,
                                                slot.align, "callback.coerce");
                for (const auto& piece : pieces)
                    StoreCoerceAt(storage, thunk->getArg(loweredIndex++), piece.second);
                value = naturalParamIsPointer
                    ? static_cast<llvm::Value*>(storage)
                    : static_cast<llvm::Value*>(b.CreateLoad(slot.structTy, storage, "callback.arg"));
            }
            naturalArgs.push_back(value);
            if (ParameterCarriesRawArrayCount(plan.params[i]))
            {
                // A function<> C signature carries the caller's count; other C-side shapes have
                // none and get the unknown-count sentinel.
                llvm::Value* count = slot.countAfter
                    ? static_cast<llvm::Value*>(thunk->getArg(loweredIndex++))
                    : static_cast<llvm::Value*>(b.getInt64(-1));
                naturalArgs.push_back(count);
            }
        }

        if (passNullEnv)
            naturalArgs.push_back(llvm::ConstantPointerNull::get(
                cflat_llvm::PointerTo(builder->getInt8Ty())));
        if (ReturnCarriesRawArrayCount(plan.ret))
            naturalArgs.push_back(plan.recipe.retCountParam
                ? static_cast<llvm::Value*>(thunk->getArg(thunk->arg_size() - 1))
                : static_cast<llvm::Value*>(b.CreateAlloca(b.getInt64Ty(), nullptr, "callback.rcount")));
        const bool voidReturn = !plan.ret.Pointer && plan.ret.TypeName == "void";
        if (plan.recipe.retSlot.kind == AbiSlot::Ignore
            || (voidReturn && plan.recipe.retSlot.kind == AbiSlot::Direct))
        {
            // The natural body call follows its own CFlat signature; the lowered recipe only
            // describes the C-side thunk, so no call attributes come from it here.
            if (naturalSretTemp)
                naturalSretSlot();
            b.CreateCall(original->getFunctionType(), original, naturalArgs);
            b.CreateRetVoid();
            builder->restoreIP(savedIP);
            return thunk;
        }

        if (cxxSretReturn)
        {
            naturalArgs.insert(naturalArgs.begin() + SRetArgIndex(plan.recipe), sret);
            auto* call = b.CreateCall(original->getFunctionType(), original, naturalArgs);
            // The natural body's params are not the lowered slots: only the result part applies.
            AbiRecipe resultOnly = plan.recipe;
            resultOnly.paramSlots.clear();
            ApplyAbiCallAttributes(call, resultOnly);
            b.CreateRetVoid();
        }
        else
        {
            llvm::Value* call = nullptr;
            if (naturalSretTemp)
            {
                // The body fills a temporary for its sret slot; its value goes to the C++ side.
                auto* naturalRet = naturalSretSlot();
                b.CreateCall(original->getFunctionType(), original, naturalArgs);
                call = b.CreateLoad(naturalSretTy, naturalRet, "callback.natval");
            }
            else
                call = b.CreateCall(original->getFunctionType(), original, naturalArgs);
            if (plan.recipe.retSlot.kind == AbiSlot::SRetReturn)
            {
                b.CreateStore(call, sret);
                b.CreateRetVoid();
                builder->restoreIP(savedIP);
                return thunk;
            }
            if (plan.recipe.retSlot.kind == AbiSlot::Direct)
                b.CreateRet(call);
            else
            {
                const auto& slot = plan.recipe.retSlot;
                auto pieces = abiPieces(slot);
                llvm::Type* holderTy = slot.coerceTy;
                if (slot.kind == AbiSlot::CoercePair)
                    holderTy = slot.structTy;
                else if (slot.kind == AbiSlot::CoerceFlat)
                    holderTy = slot.coerceStructTy;
                auto* storage = AllocaForCoerce(slot.structTy, holderTy,
                                                 slot.align, "callback.ret");
                b.CreateStore(call, storage);
                if (slot.kind == AbiSlot::CoerceToInt)
                    b.CreateRet(LoadCoerceAt(storage, pieces.front().first, pieces.front().second));
                else
                {
                    llvm::Value* result = llvm::UndefValue::get(loweredTy->getReturnType());
                    for (size_t i = 0; i < pieces.size(); ++i)
                        result = b.CreateInsertValue(result,
                            LoadCoerceAt(storage, pieces[i].first, pieces[i].second),
                            { static_cast<unsigned>(i) });
                    b.CreateRet(result);
                }
            }
        }
        builder->restoreIP(savedIP);
        return thunk;
    }

llvm::Value* LLVMBackend::WrapCFuncPtrAsFatStruct(llvm::Value* cFnPtrValue, const TypeAndValue& fpTV)
{
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        // Build the C-side LLVM FunctionType from the TypeAndValue (no env arg).
        std::vector<llvm::Type*> paramTypes;
        for (const auto& p : fpTV.Rare.get().FuncPtrParams)
        {
            TypeAndValue pTV; pTV.TypeName = p.TypeName; pTV.Pointer = p.Pointer;
            pTV.IsMove = p.IsMove;
            paramTypes.push_back(GetType(pTV));
            if (ParameterCarriesRawArrayCount(pTV))
                paramTypes.push_back(builder->getInt64Ty());
        }
        TypeAndValue retTV;
        retTV.TypeName = fpTV.Rare.get().FuncPtrReturnTypeName;
        retTV.Pointer  = fpTV.FuncPtrReturnPointer;
        retTV.IsMove   = fpTV.FuncPtrReturnOwned;
        retTV.IsAlias  = fpTV.FuncPtrReturnAlias;
        llvm::Type* returnType = GetType(retTV);
        if (!retTV.Pointer && !retTV.IsAlias
            && ReturnsViaSretAbi(retTV.TypeName))
        {
            auto* structTy = GetType(retTV);
            if (structTy != nullptr && structTy->isStructTy())
            {
                paramTypes.insert(paramTypes.begin(), cflat_llvm::PointerTo(structTy));
                returnType = builder->getVoidTy();
            }
        }
        if (ReturnCarriesRawArrayCount(retTV))
            paramTypes.push_back(cflat_llvm::PointerTo(builder->getInt64Ty()));
        TypeAndValue cxxRecipeRet;
        std::vector<TypeAndValue> cxxRecipeParams;
        UnpackFuncPtrSignature(fpTV, cxxRecipeRet, cxxRecipeParams);
        AbiRecipe cxxSretRecipe = ComputeCxxReturnAbiRecipe(cxxRecipeRet, cxxRecipeParams);
        auto* cFnTy = llvm::FunctionType::get(returnType, paramTypes, false);

        auto* thunk    = GetOrCreateCFuncPtrThunk(cFnTy,
                                                  cxxSretRecipe.retSlot.kind == AbiSlot::SRetReturn
                                                      ? &cxxSretRecipe : nullptr,
                                                  ReturnCarriesRawArrayCount(retTV));
        auto* thunkI8  = builder->CreateBitCast(thunk, i8PtrTy, "thunk_i8");
        auto* envI8    = builder->CreateBitCast(cFnPtrValue, i8PtrTy, "cfnret_i8");
        auto* closureTy = GetClosureFatPtrType();
        llvm::Value* fat = llvm::UndefValue::get(closureTy);
        fat = builder->CreateInsertValue(fat, thunkI8, {0u});
        fat = builder->CreateInsertValue(fat, envI8,   {1u});
        return fat;
    }

const LLVMBackend::AbiRecipe* LLVMBackend::CxxSignaturePlanRecipe(
    const TypeAndValue& ret, const std::vector<TypeAndValue>& params)
{
    auto byValueClass = [this](const TypeAndValue& tv) {
        return !tv.Pointer && !tv.IsAlias && !tv.IsArrayView && IsCxxRecord(tv.TypeName);
    };
    if (!byValueClass(ret) && !std::any_of(params.begin(), params.end(), byValueClass))
        return nullptr;
    // An alias slot is a pointer here, but the key spells it like the by-value one the header declares.
    auto aliasSlot = [](const TypeAndValue& tv) { return !tv.Pointer && tv.IsAlias; };
    if (aliasSlot(ret) || std::any_of(params.begin(), params.end(), aliasSlot))
        return nullptr;
    const std::string key = FunctionPointerAbiKey(ret, params);
    if (auto it = cxxFunctionPointerAbiPlans_.find(key); it != cxxFunctionPointerAbiPlans_.end())
        return &it->second.recipe;
    // The classes this signature names are mapped now: complete the plans import had to leave.
    // Projection can import more (and re-enter here), so the list is detached while it is walked.
    std::vector<cflat_cinterop::RawFunctionPointerAbi> pending;
    pending.swap(cxxPendingFunctionPointerAbis_);
    for (auto& raw : pending)
    {
        CxxFunctionPointerAbiPlan plan;
        std::string mismatch;
        if (raw.paramTypes.size() != params.size() || !MapCxxFunctionPointerAbi(raw, plan)
            || FunctionPointerAbiKey(plan.ret, plan.params) != key)
        {
            cxxPendingFunctionPointerAbis_.push_back(std::move(raw));
            continue;
        }
        if (BuildCxxFunctionPointerAbi(raw, plan, mismatch))
            cxxLazyFunctionPointerRecipes_.emplace(key, std::move(plan.recipe));
        else   // refused like at import
            cxxFunctionPointerAbiRefusals_.emplace(key, mismatch.empty() ? raw.signature : mismatch);
    }
    auto lazy = cxxLazyFunctionPointerRecipes_.find(key);
    return lazy == cxxLazyFunctionPointerRecipes_.end() ? nullptr : &lazy->second;
}

std::string LLVMBackend::CxxSlotMisreadWithoutPlan(const TypeAndValue& ret,
                                                   const std::vector<TypeAndValue>& params)
{
    auto misread = [this](const TypeAndValue& tv) {
        if (tv.Pointer || tv.IsAlias || tv.IsArrayView || !IsCxxRecord(tv.TypeName)
            || IsForeignNontrivialCxxClass(tv.TypeName))
            return false;
        const CxxClassInfo* info = GetCxxClassInfo(tv.TypeName);
        if (info == nullptr || !info->passedInFpRegisters || !CxxRecordHidesAbiFields(tv.TypeName))
            return false;
        auto record = dataStructures.find(ResolveTypeAlias(tv.TypeName));
        return record == dataStructures.end()
            || fpRecordLeaves_.find(record->second.StructType) == fpRecordLeaves_.end();
    };
    std::string found;
    if (misread(ret)) found = ret.TypeName;
    for (size_t i = 0; i < params.size() && found.empty(); ++i)
        if (misread(params[i])) found = params[i].TypeName;
    if (found.empty() || CxxSignaturePlanRecipe(ret, params) != nullptr) return {};
    return found;
}

std::string LLVMBackend::CxxUndeclaredCallbackClass(const TypeAndValue& ret,
                                                    const std::vector<TypeAndValue>& params)
{
    for (const auto& p : params)
    {
        if (p.Pointer || p.IsAlias || p.IsArrayView || !IsCxxRecord(p.TypeName)
            || IsForeignNontrivialCxxClass(p.TypeName))
            continue;
        const CxxClassInfo* info = GetCxxClassInfo(p.TypeName);
        if (info != nullptr && info->passedInFpRegisters && CxxRecordHidesAbiFields(p.TypeName))
            return CxxSignaturePlanRecipe(ret, params) != nullptr ? std::string() : p.TypeName;
    }
    return {};
}

std::string LLVMBackend::CxxRefusedCallbackClass(const TypeAndValue& ret,
                                                 const std::vector<TypeAndValue>& params)
{
    const std::string misread = CxxSlotMisreadWithoutPlan(ret, params);
    return misread.empty() ? CxxUndeclaredCallbackClass(ret, params) : misread;
}

void LLVMBackend::RefuseUnplannedCxxCallback(const std::string& typeName)
{
    TypeAndValue type;
    type.TypeName = ResolveTypeAlias(typeName);
    LogError(std::format("callback passing C++ class type '{}' by value is not supported here: the header "
                         "declares no function pointer type with this signature; take a pointer or reference",
                         SpellType(*this, type)));
}

bool LLVMBackend::CallbackValueIsNotCFlat(llvm::Value* value, bool localHistory, int depth) const
{
        if (value == nullptr || depth > 8) return false;
        value = value->stripPointerCasts();
        if (llvm::isa<llvm::ConstantPointerNull>(value)) return true;
        if (auto* fn = llvm::dyn_cast<llvm::Function>(value)) return IsCxxFunctionSymbol(fn);
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(value))
            return IsCxxFunctionSymbol(call->getCalledFunction());
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value))
            return phi->getNumIncomingValues() != 0
                && llvm::all_of(phi->incoming_values(), [&](const llvm::Use& arm) {
                       return CallbackValueIsNotCFlat(arm.get(), localHistory, depth + 1);
                   });
        if (auto* select = llvm::dyn_cast<llvm::SelectInst>(value))
            return CallbackValueIsNotCFlat(select->getTrueValue(), localHistory, depth + 1)
                && CallbackValueIsNotCFlat(select->getFalseValue(), localHistory, depth + 1);
        auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
        return load != nullptr && CallbackSlotHoldsNoCFlat(load->getPointerOperand(), localHistory, depth);
}

bool LLVMBackend::IsCxxFunctionSymbol(const llvm::Function* fn) const
{
        const FunctionSymbol* symbol = fn != nullptr ? FindSymbolForFunction(fn) : nullptr;
        return symbol != nullptr && symbol->IsCxx;
}

bool LLVMBackend::CallbackSlotHoldsNoCFlat(llvm::Value* address, bool localHistory, int depth) const
{
        address = address->stripPointerCasts();
        // A member of a C++ class object, a C++ global, or the address a C++ call returned.
        for (int step = 0; step < 16; ++step)
        {
            auto* gep = llvm::dyn_cast<llvm::GEPOperator>(address);
            if (gep == nullptr) break;
            if (auto* st = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
                st != nullptr && !st->isLiteral() && IsCxxRecord(ResolveTypeAlias(st->getName().str())))
                return true;
            address = gep->getPointerOperand()->stripPointerCasts();
        }
        if (auto* global = llvm::dyn_cast<llvm::GlobalVariable>(address)) return global->isDeclaration();
        if (auto* call = llvm::dyn_cast<llvm::CallBase>(address))
            return IsCxxFunctionSymbol(call->getCalledFunction());
        auto* slot = llvm::dyn_cast<llvm::AllocaInst>(address);
        if (slot == nullptr || !localHistory) return false;
        // A local: every value stored so far, and no other use of its address.
        bool stored = false;
        for (llvm::User* user : slot->users())
        {
            if (llvm::isa<llvm::LoadInst>(user)) continue;
            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (store == nullptr || store->getPointerOperand() != slot
                || !CallbackValueIsNotCFlat(store->getValueOperand(), localHistory, depth + 1))
                return false;
            stored = true;
        }
        return stored;
}

std::string LLVMBackend::RefusedCallbackArgument(const NamedVariable& arg, bool& bareFunction, bool& misread)
{
        bareFunction = misread = false;
        const TypeAndValue& original = arg.HasOriginalArgumentType ? arg.OriginalArgumentType.get()
                                                                   : arg.TypeAndValue;
        llvm::Value* value = arg.Primary != nullptr ? arg.Primary->stripPointerCasts() : nullptr;
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value))
        {
            bareFunction = true;
            if (auto it = cxxUnplannedCallbackThunks_.find(fn); it != cxxUnplannedCallbackThunks_.end())
                return it->second;
        }
        const TypeAndValue* signature = original.IsThinFnPtr() ? &original
            : arg.TypeAndValue.IsThinFnPtr() ? &arg.TypeAndValue : nullptr;
        if (signature == nullptr) return {};
        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(*signature, ret, params);
        std::string refused = CxxRefusedCallbackClass(ret, params);
        if (refused.empty()) return {};
        // A misread shape is garbage once a CFlat function gets there: what a local held so far is no proof.
        misread = !CxxSlotMisreadWithoutPlan(ret, params).empty();
        // An argument not loaded yet still names its slot.
        const bool fromSlot = value != nullptr && arg.Storage != nullptr
            && value == arg.Storage->stripPointerCasts();
        // A C++ class field at offset 0 strips to its object: only a pointer-typed local is a CFlat slot.
        if (auto* local = fromSlot ? llvm::dyn_cast<llvm::AllocaInst>(value) : nullptr;
            fromSlot && signature->FuncPtrFromCxx
            && (local == nullptr || !local->getAllocatedType()->isPointerTy()))
            return {};
        if (fromSlot ? CallbackSlotHoldsNoCFlat(value, !misread) : CallbackValueIsNotCFlat(value, !misread)) return {};
        return refused;
}

bool LLVMBackend::CxxInstanceNamesCallback(const std::string& typeName, const TypeAndValue& callback) const
{
        TypeAndValue wantedRet;
        std::vector<TypeAndValue> wantedParams;
        UnpackFuncPtrSignature(callback, wantedRet, wantedParams);
        const std::string wanted = FunctionPointerAbiKey(wantedRet, wantedParams);
        auto names = [&](auto&& self, const TypeSpelling& type) -> bool {
            for (const TypeSpelling& arg : type.args)
            {
                if (arg.thinClosure && !arg.bareFunction)
                    if (const TypeAndValue* thin = GetEncodedClosureType(MangleType(*this, arg)))
                    {
                        TypeAndValue ret;
                        std::vector<TypeAndValue> params;
                        UnpackFuncPtrSignature(*thin, ret, params);
                        if (FunctionPointerAbiKey(ret, params) == wanted) return true;
                    }
                if (!arg.closure && self(self, arg)) return true;
            }
            return false;
        };
        TypeSpelling type;
        return !typeName.empty() && DemangleType(*this, ResolveTypeAlias(typeName), type) && names(names, type);
}

void LLVMBackend::JudgeCxxTemplateCallbacks(const std::string& calleeName, const std::string& ownerType,
                                            const std::vector<NamedVariable>& arguments)
{
        std::string bindKinds;
        bool judged = false;
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            bool bareFunction = false, misread = false;
            const std::string refused = RefusedCallbackArgument(arguments[i], bareFunction, misread);
            if (refused.empty()) continue;
            if (!judged)
                if (auto sigs = cxxFunctionSignatures_.find(calleeName);
                    sigs != cxxFunctionSignatures_.end() && !sigs->second.empty())
                    bindKinds = sigs->second.back().paramBindKinds;
            judged = true;
            // A reference to a function<> variable is a C++ slot of that pointer type (std::swap).
            const char kind = i < bindKinds.size() ? bindKinds[i] : '.';
            const std::string owner = !ownerType.empty() ? ownerType : arguments.front().TypeAndValue.TypeName;
            if (!bareFunction && !misread && (kind == 'r' || kind == 'R' || kind == 'k')
                && !IsStdFunctionSpecialization(ResolveTypeAlias(owner)))
                continue;
            const TypeAndValue& original = arguments[i].HasOriginalArgumentType
                ? arguments[i].OriginalArgumentType.get() : arguments[i].TypeAndValue;
            if (!misread && original.IsThinFnPtr() && CxxInstanceNamesCallback(owner, original)) continue;
            RefuseUnplannedCxxCallback(refused);
        }
        if (judged) cxxAcceptedCallbackCallees_.insert(calleeName);
}

void LLVMBackend::RefuseUnplannedCallbackConversion(const NamedVariable& arg, const std::string& typeName)
{
        bool bareFunction = false, misread = false;
        const std::string refused = RefusedCallbackArgument(arg, bareFunction, misread);
        if (refused.empty()) return;
        const TypeAndValue& original = arg.HasOriginalArgumentType ? arg.OriginalArgumentType.get()
                                                                   : arg.TypeAndValue;
        if (!bareFunction && !misread && original.IsThinFnPtr() && CxxInstanceNamesCallback(typeName, original)) return;
        RefuseUnplannedCxxCallback(refused);
}

void LLVMBackend::RefuseUnplannedCallbackStore(const TypeAndValue& slot, llvm::Value* value,
                                               llvm::Value* address)
{
    // A CFlat local holding the pointer is not a hand-over; null is no function.
    if (!slot.IsThinFnPtr() || !slot.FuncPtrFromCxx
        || llvm::isa_and_nonnull<llvm::ConstantPointerNull>(value)
        || llvm::isa_and_nonnull<llvm::AllocaInst>(address))
        return;
    TypeAndValue ret;
    std::vector<TypeAndValue> params;
    UnpackFuncPtrSignature(slot, ret, params);
    if (const std::string misread = CxxSlotMisreadWithoutPlan(ret, params); !misread.empty())
        RefuseUnplannedCxxCallback(misread);
}

void LLVMBackend::RefuseUnplannedCallbackArguments(const std::vector<llvm::Value*>& args)
{
    if (cxxUnplannedCallbackThunks_.empty()) return;
    for (llvm::Value* arg : args)
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(arg != nullptr ? arg->stripPointerCasts() : nullptr))
            if (auto it = cxxUnplannedCallbackThunks_.find(fn); it != cxxUnplannedCallbackThunks_.end())
                RefuseUnplannedCxxCallback(it->second);
}

bool LLVMBackend::CxxRecordHidesAbiFields(const std::string& typeName) const
{
    auto it = dataStructures.find(ResolveTypeAlias(typeName));
    if (it == dataStructures.end()) return false;
    // A union is laid out as storage for its largest member, so its register class is not visible.
    if (it->second.IsUnion || cxxOpaqueFieldOwners_.count(it->second.StructType) != 0) return true;
    for (const auto& field : it->second.StructFields)
        if (field.VariableName == "__cxx_storage"
            || (!field.Pointer && field.TypeName != typeName && CxxRecordHidesAbiFields(field.TypeName)))
            return true;
    return false;
}

bool LLVMBackend::IsEmptyCxxValueOmittedOnItanium(const TypeAndValue& tv)
{
    if (tv.Pointer || tv.IsAlias || tv.IsArrayView || targetWindows_) return false;
    const CxxClassInfo* info = GetCxxClassInfo(tv.TypeName);
    return info != nullptr && info->isEmptyRecord;
}

bool LLVMBackend::ThinFnPtrUsesCAbi(const TypeAndValue& ret, const std::vector<TypeAndValue>& params,
                                    AbiRecipe& outRecipe)
{
        // An alias closure param is a pointer on both sides, so it does not itself need ABI lowering.
        std::vector<TypeAndValue> pointerParams = params;
        bool hasAliasByPointerParam = false;
        bool hasInPlaceParam = false;
        for (auto& p : pointerParams)
        {
            // An in-place param crosses the C ABI BY VALUE (C recipe); its native body takes the
            // address, so the thunk materializes a slot. Only the thunk need is recorded here.
            if (ParameterUsesInPlaceStorage(p)) hasInPlaceParam = true;
            if (ParameterIsAliasByPointer(p))
            {
                p.Pointer = true;
                p.IsAlias = false;
                hasAliasByPointerParam = true;
            }
        }
        // One classification for every thin function<> and C++ closure call: clang's plan when the
        // header registered the function type (it knows HFAs and empty classes), else the C rules.
        if (!hasInPlaceParam)
            if (const AbiRecipe* planned = CxxSignaturePlanRecipe(ret, params))
            {
                outRecipe = *planned;
                for (size_t i = 0; i < params.size() && i < outRecipe.paramSlots.size(); ++i)
                    if (ParameterCarriesRawArrayCount(params[i]))
                        outRecipe.paramSlots[i].countAfter = true;
                outRecipe.retCountParam = ReturnCarriesRawArrayCount(ret);
                return outRecipe.hasLowering;
            }
        AbiRecipe cRecipe = ComputeAbiRecipe(ret, pointerParams);
        // An empty C++ class has no register slot on Itanium; the C rules would pass an i8 or i64.
        for (size_t i = 0; i < params.size() && i < cRecipe.paramSlots.size(); ++i)
            if (IsEmptyCxxValueOmittedOnItanium(params[i]))
            {
                cRecipe.paramSlots[i] = AbiSlot{};
                cRecipe.paramSlots[i].kind = AbiSlot::Ignore;
                cRecipe.hasLowering = true;
            }
        const NarrowIntExtPolicy extPolicy = GetNarrowIntExtPolicy();
        TypeAndValue returnShape = ret;
        if (returnShape.Rare.get().EnumBacking.empty() && !returnShape.TypeName.empty())
        {
            std::string backing = GetEnumBackingType(returnShape.TypeName);
            if (!backing.empty() || returnShape.Rare.engaged())
                returnShape.Rare.mut().EnumBacking = std::move(backing);
        }
        const int returnBits = returnShape.TypeName == "bool" ? 1 : returnShape.IsInteger();
        // A narrow return needs an ABI thunk even when both signatures use the same LLVM type.
        // An alias closure signature stays on the CFlat ABI even with a narrow return.
        const bool narrowReturnNeedsExt = !hasAliasByPointerParam && !ret.Pointer && !ret.IsAlias
            && returnBits > 0 && returnBits < 32
            && (extPolicy == NarrowIntExtPolicy::All
                || (extPolicy == NarrowIntExtPolicy::BoolOnly && ret.TypeName == "bool"));
        // Decided per slot. A class clang passes by the C rules (canPassInRegisters) takes the C
        // classification in its own slot; any other C++ class keeps the natural indirect convention.
        auto registerPassedValue = [&](const TypeAndValue& tv) {
            return !tv.Pointer && !tv.IsAlias && IsRegisterPassedCxxClass(tv.TypeName);
        };
        const bool anyRegisterPassed = registerPassedValue(ret)
            || std::any_of(params.begin(), params.end(), registerPassedValue);
        if (!cRecipe.hasLowering && !narrowReturnNeedsExt && !hasInPlaceParam && !anyRegisterPassed)
            return false;
        const AbiRecipe cxxRecipe = ComputeCxxReturnAbiRecipe(ret, params);
        // A nontrivial class slot is natural, but its neighbours still take the C rules: with no
        // clang plan, `(std::string, S8)` passed bare would hand S8 to the body in the wrong registers.
        auto nontrivialClassValue = [&](const TypeAndValue& tv) {
            return !tv.Pointer && !tv.IsAlias && !tv.IsArrayView && IsForeignNontrivialCxxClass(tv.TypeName);
        };
        // An owning CFlat struct beside it stays natural: its body borrows the caller's slot.
        const bool mergeSlots = anyRegisterPassed || (cxxRecipe.hasLowering && !hasInPlaceParam
            && (nontrivialClassValue(ret) || std::any_of(params.begin(), params.end(), nontrivialClassValue)));
        if (!mergeSlots)
        {
            // Only natural slots: the natural body already matches clang's convention.
            if (cxxRecipe.hasLowering) return false;
        }
        else
        {
            const AbiSlot kNoSlot;
            auto slotFor = [&](const TypeAndValue& tv, const AbiSlot& cxxSlot, const AbiSlot& cSlot,
                               bool isReturn) {
                if (!registerPassedValue(tv))
                    return cxxSlot.kind != AbiSlot::Direct ? cxxSlot : cSlot;
                // MS ABI returns such a class through sret, though it passes it by the C rules.
                if (targetWindows_) return isReturn ? cxxSlot : cSlot;
                // Itanium passes an empty class in no register at all.
                if (IsEmptyRegisterPassedCxxClass(tv.TypeName))
                {
                    AbiSlot ignored;
                    ignored.kind = AbiSlot::Ignore;
                    return ignored;
                }
                return cSlot;
            };
            AbiRecipe desired = cRecipe;
            bool differs = false;
            auto noteSlot = [&](const AbiSlot& want, const AbiSlot& natural) {
                // SysV byval (bytes on the stack) is not the natural body's plain pointer; MS x64 is.
                if (want.kind != natural.kind || (!targetWindows_ && want.kind == AbiSlot::ByVal
                        && want.indirectByVal != natural.indirectByVal))
                    differs = true;
            };
            const AbiSlot& cxxRet = cxxRecipe.retSlot;
            desired.retSlot = slotFor(ret, cxxRet, cRecipe.retSlot, true);
            noteSlot(desired.retSlot, cxxRet.kind != AbiSlot::Direct ? cxxRet : kNoSlot);
            for (size_t i = 0; i < params.size() && i < cRecipe.paramSlots.size(); ++i)
            {
                const AbiSlot cxxSlot = i < cxxRecipe.paramSlots.size() ? cxxRecipe.paramSlots[i] : kNoSlot;
                desired.paramSlots[i] = slotFor(params[i], cxxSlot, cRecipe.paramSlots[i], false);
                noteSlot(desired.paramSlots[i], cxxSlot.kind != AbiSlot::Direct ? cxxSlot : kNoSlot);
            }
            if (!differs && !narrowReturnNeedsExt && !hasInPlaceParam) return false;
            desired.hasLowering = desired.retSlot.kind != AbiSlot::Direct;
            for (const auto& slot : desired.paramSlots)
                if (slot.kind != AbiSlot::Direct) desired.hasLowering = true;
            outRecipe = desired;
            for (size_t i = 0; i < params.size() && i < outRecipe.paramSlots.size(); ++i)
                if (ParameterCarriesRawArrayCount(params[i]))
                    outRecipe.paramSlots[i].countAfter = true;
            outRecipe.retCountParam = ReturnCarriesRawArrayCount(ret);
            return true;
        }
        outRecipe = cRecipe;
        // Raw-array counts are part of this signature: an explicit i64 after each counted
        // parameter, and a trailing pointer for a counted return (caller and thunk both read it).
        for (size_t i = 0; i < params.size() && i < outRecipe.paramSlots.size(); ++i)
            if (ParameterCarriesRawArrayCount(params[i]))
                outRecipe.paramSlots[i].countAfter = true;
        outRecipe.retCountParam = ReturnCarriesRawArrayCount(ret);
        return true;
    }

llvm::Function* LLVMBackend::GetOrCreateNativeExternCAbiEntry(
    llvm::Function* ext, const FunctionSymbol& symbol, const TypeAndValue& ret,
    const std::vector<TypeAndValue>& params, const AbiRecipe& cAbi)
{
    if (ext->getFunctionType() == BuildExternFunctionType(ret, params, false, cAbi))
        return ext;
    auto* natural = GetOrCreateCAbiFunctionThunk(symbol, FuncPtrSigOfSymbol(symbol));
    CxxFunctionPointerAbiPlan plan{ ret, params, cAbi };
    return GetOrCreateReverseAbiFunctionThunk(natural, plan);
}

llvm::Value* LLVMBackend::BareFunctionToThinValue(llvm::Value* val, const TypeAndValue* thinTV)
{
        if (thinTV != nullptr) RefuseUnplannedCallbackStore(*thinTV, val, nullptr);
        auto* fn = llvm::dyn_cast_or_null<llvm::Function>(val);
        if (fn == nullptr) return val;
        if (thinTV != nullptr) return MakeThinFnPtrValue(fn, *thinTV);
        const auto* symbol = FindSymbolForFunction(fn);
        if (symbol == nullptr) return val;
        return MakeThinFnPtrValue(fn, FuncPtrSigOfSymbol(*symbol));
}

bool LLVMBackend::CxxCallableNeedsRawArrayCountAdapter(
    const TypeAndValue& source, const TypeAndValue& target) const
{
        if (source.FuncPtrVariadic != target.FuncPtrVariadic) return false;
        std::vector<FuncPtrComponent> sourceComponents, targetComponents;
        if (!FuncPtrSignatureOf(source, sourceComponents)
            || !FuncPtrSignatureOf(target, targetComponents)
            || sourceComponents.size() != targetComponents.size())
            return false;
        for (size_t i = 0; i < sourceComponents.size(); ++i)
            if (!sourceComponents[i].Known || !targetComponents[i].Known
                || ComponentsProvablyDiffer(sourceComponents[i], targetComponents[i]))
                return false;

        TypeAndValue sourceRet, targetRet;
        std::vector<TypeAndValue> sourceParams, targetParams;
        UnpackFuncPtrSignature(source, sourceRet, sourceParams);
        UnpackFuncPtrSignature(target, targetRet, targetParams);
        if (sourceParams.size() != targetParams.size()) return false;
        bool needsAdapter = ReturnCarriesRawArrayCount(sourceRet)
            != ReturnCarriesRawArrayCount(targetRet);
        for (size_t i = 0; i < sourceParams.size(); ++i)
            needsAdapter = needsAdapter
                || ParameterCarriesRawArrayCount(sourceParams[i])
                    != ParameterCarriesRawArrayCount(targetParams[i]);
        return needsAdapter;
}

llvm::Value* LLVMBackend::MakeThinFnPtrValue(llvm::Value* fn, const TypeAndValue& fpTV,
                                             bool cxxCallable)
{
        // A reverse thunk is already the thin C-ABI entry of its signature (a template argument or
        // a converted callee bound it earlier): wrapping it again would pass the lowered slots twice.
        if (auto* lowered = llvm::dyn_cast_or_null<llvm::Function>(fn);
            lowered != nullptr && lowered->getName().starts_with("__cflat_reverse_abi_"))
        {
            TypeAndValue ret;
            std::vector<TypeAndValue> params;
            UnpackFuncPtrSignature(fpTV, ret, params);
            if (const std::string slot = CxxSlotMisreadWithoutPlan(ret, params); !slot.empty())
                RefuseUnplannedCxxCallback(slot);
            return fn;
        }
        if (auto* function = llvm::dyn_cast_or_null<llvm::Function>(fn))
            RecordAliasReturnAddressUse(function);
        if (auto* original = llvm::dyn_cast<llvm::Function>(fn))
        {
            std::vector<TypeAndValue> params;
            TypeAndValue ret;
            UnpackFuncPtrSignature(fpTV, ret, params);
            auto planIt = cxxFunctionPointerAbiPlans_.find(FunctionPointerAbiKey(ret, params));
            const auto* symbol = FindSymbolForFunction(original);
            const TypeAndValue sourceSig = symbol != nullptr
                ? FuncPtrSigOfSymbol(*symbol) : TypeAndValue{};
            const bool needsRawCountAdapter = cxxCallable && symbol != nullptr
                && !symbol->External
                && CxxCallableNeedsRawArrayCountAdapter(sourceSig, fpTV);
            auto buildRawCountAdapter = [&](const AbiRecipe& targetRecipe) -> llvm::Value* {
                if (!needsRawCountAdapter) return nullptr;
                if (targetRecipe.paramSlots.size() != params.size()
                    || targetRecipe.retCountParam)
                    return nullptr;
                for (const auto& slot : targetRecipe.paramSlots)
                    if (slot.countAfter || slot.kind == AbiSlot::Ignore)
                        return nullptr;
                TypeAndValue sourceRet;
                std::vector<TypeAndValue> sourceParams;
                UnpackFuncPtrSignature(sourceSig, sourceRet, sourceParams);
                CxxFunctionPointerAbiPlan adapterPlan{
                    sourceRet, sourceParams, targetRecipe
                };
                auto* adapter = GetOrCreateReverseAbiFunctionThunk(original, adapterPlan);
                return adapter != nullptr
                    ? builder->CreateBitCast(adapter, BuildThinFnPtrType(fpTV), "thinfn")
                    : nullptr;
            };
            if (planIt != cxxFunctionPointerAbiPlans_.end())
            {
                const auto& plan = planIt->second;
                for (const auto& p : plan.params)
                    if (p.IsRvalueRef)
                    {
                        LogError(std::format(
                            "callback parameter of C++ rvalue reference type '{}' is not "
                            "supported; take a pointer or lvalue reference", p.TypeName));
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                    }
                if (!plan.ret.Pointer && IsForeignNontrivialCxxClass(plan.ret.TypeName))
                {
                    LogError("callback result of nontrivial C++ class type by value is not "
                             "supported; take a pointer or reference");
                    return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                }
                // A nontrivial class by value stays refused on a named callback: the
                // existing err_cpp_callback_nontrivial_by_value pins it.
                for (const auto& p : plan.params)
                    if (!p.Pointer && IsForeignNontrivialCxxClass(p.TypeName))
                    {
                        LogError("callback parameter of nontrivial C++ class type by value is "
                                 "not supported; take a pointer or reference");
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                    }
                for (size_t i = 0; i < plan.recipe.paramSlots.size() && i < plan.params.size(); ++i)
                    if (plan.recipe.paramSlots[i].kind == AbiSlot::Ignore
                        && !IsEmptyCxxValueOmittedOnItanium(plan.params[i]))
                    {
                        LogError("callback parameter has an ABI slot omitted by the natural "
                                 "C++ signature; this callback shape is not supported");
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                    }
                if (needsRawCountAdapter)
                {
                    if (auto* adapter = buildRawCountAdapter(plan.recipe)) return adapter;
                    LogError("cannot adapt this CFlat ownership-count callback to the C++ callable ABI");
                    return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                }
                if (plan.recipe.hasLowering)
                {
                    if (symbol != nullptr && symbol->External && symbol->Recipe.hasLowering)
                        return builder->CreateBitCast(original, BuildThinFnPtrType(fpTV),
                                                      "thinfn");
                    fn = GetOrCreateReverseAbiFunctionThunk(original, plan);
                    if (fn == nullptr)
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                }
                else
                {
                    // A registered C++ callback recipe can be ABI-natural while a thin CFlat
                    // function pointer still needs C ABI extension attributes (for example i16).
                    AbiRecipe cAbi;
                    if (ThinFnPtrUsesCAbi(ret, params, cAbi))
                    {
                        if (symbol != nullptr && symbol->External && symbol->Recipe.hasLowering)
                            fn = GetOrCreateNativeExternCAbiEntry(
                                original, *symbol, ret, params, cAbi);
                        else if (symbol == nullptr || !symbol->External)
                        {
                            CxxFunctionPointerAbiPlan cPlan{ ret, params, cAbi };
                            fn = GetOrCreateReverseAbiFunctionThunk(original, cPlan);
                        }
                        if (fn == nullptr)
                            return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                    }
                }
            }
            else
            {
                // No plan for this shape. If the C++ import REFUSED it, say so here rather than
                // lowering it with the C heuristic and hoping the ABI agrees. Only shapes that
                // name an imported C++ record can collide with a refusal, so a purely native
                // function pointer is unaffected.
                CxxSignaturePlanRecipe(ret, params);   // completes a pending plan, or refuses it
                if (!cxxFunctionPointerAbiRefusals_.empty())
                {
                    bool namesCxxRecord = IsCxxRecord(ret.TypeName);
                    for (const auto& p : params)
                        if (IsCxxRecord(p.TypeName)) namesCxxRecord = true;
                    if (namesCxxRecord)
                    {
                        auto refusal = cxxFunctionPointerAbiRefusals_.find(
                            FunctionPointerAbiKey(ret, params));
                        if (refusal != cxxFunctionPointerAbiRefusals_.end())
                        {
                            LogError(std::format(
                                "this callback shape is not supported by the C++ binding: {}",
                                refusal->second));
                            return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                        }
                    }
                }
                if (needsRawCountAdapter)
                {
                    AbiRecipe cxxRecipe = ComputeAbiRecipe(ret, params);
                    if (auto* adapter = buildRawCountAdapter(cxxRecipe)) return adapter;
                    LogError("cannot adapt this CFlat ownership-count callback to the C++ callable ABI");
                    return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                }
                // Every call through a thin function<> uses the C ABI of its signature. An extern
                // definition already has that lowering, so its address is stored as is; a
                // non-extern CFlat callee gets a C-ABI reverse thunk that calls the natural body.
                AbiRecipe cAbi;
                if (ThinFnPtrUsesCAbi(ret, params, cAbi))
                {
                    if (symbol != nullptr && symbol->External && symbol->Recipe.hasLowering)
                        fn = GetOrCreateNativeExternCAbiEntry(original, *symbol, ret, params, cAbi);
                    else if (symbol == nullptr || !symbol->External)
                    {
                        CxxFunctionPointerAbiPlan plan{ ret, params, cAbi };
                        fn = GetOrCreateReverseAbiFunctionThunk(original, plan);
                    }
                    if (fn == nullptr)
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                }
            }
            if (fn == original && symbol != nullptr && !symbol->External
                && ReturnCarriesRawArrayCount(ret))
            {
                const TypeAndValue source = FuncPtrSigOfSymbol(*symbol);
                bool canAdapt = source.Rare.get().FuncPtrParams.size() < params.size()
                    && FuncPtrBindReason(source, fpTV, true).empty();
                for (size_t i = 0; canAdapt && i < source.Rare.get().FuncPtrParams.size(); ++i)
                    if (source.Rare.get().FuncPtrParams[i].IsMove != params[i].IsMove
                        || (source.Rare.get().FuncPtrParams[i].AllocAlignValue != 0
                            && params[i].AllocAlignValue != 0
                            && source.Rare.get().FuncPtrParams[i].AllocAlignValue != params[i].AllocAlignValue))
                        canAdapt = false;
                if (canAdapt)
                {
                    auto* adapter = GetOrCreateThinCallableAdapter(original, fpTV,
                        source.Rare.get().FuncPtrParams.size(), false);
                    if (adapter == nullptr)
                    {
                        LogError("cannot adapt this owned-return function to the function-pointer slot");
                        return llvm::UndefValue::get(BuildThinFnPtrType(fpTV));
                    }
                    fn = adapter;
                }
            }
        }
        return builder->CreateBitCast(fn, BuildThinFnPtrType(fpTV), "thinfn");
    }

llvm::Value* LLVMBackend::CoerceClosureFatToThin(llvm::Value* fatVal, const TypeAndValue& thinTV)
{
        if (ClosureForwarderOf(fatVal) != nullptr)
        {
            // Forwarder closure: the env slot is the C-ABI entry itself.
            auto* env = builder->CreateExtractValue(fatVal, {1u}, "clo_env");
            return builder->CreateBitCast(env, BuildThinFnPtrType(thinTV), "thinfn");
        }
        // A constant closure body with a C-ABI signature (native aggregate lowering) gets the same
        // reverse thunk a named function gets, with the env slot filled by null.
        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(thinTV, ret, params);
        AbiRecipe cAbi;
        auto* code = builder->CreateExtractValue(fatVal, {0u}, "clo_code");
        if (auto* body = llvm::dyn_cast<llvm::Function>(code->stripPointerCasts());
            body != nullptr && ThinFnPtrUsesCAbi(ret, params, cAbi))
        {
            CxxFunctionPointerAbiPlan plan{ ret, params, cAbi };
            auto* thunk = GetOrCreateReverseAbiFunctionThunk(body, plan, {}, false, true);
            if (thunk == nullptr)
                return llvm::UndefValue::get(BuildThinFnPtrType(thinTV));
            return builder->CreateBitCast(thunk, BuildThinFnPtrType(thinTV), "thinfn");
        }
        if (auto* body = llvm::dyn_cast<llvm::Function>(code->stripPointerCasts());
            body != nullptr && ReturnCarriesRawArrayCount(ret))
        {
            auto* thunk = GetOrCreateThinCallableAdapter(body, thinTV, params.size(), true);
            if (thunk == nullptr)
            {
                LogError("cannot adapt this owned-return closure to the function-pointer slot");
                return llvm::UndefValue::get(BuildThinFnPtrType(thinTV));
            }
            return builder->CreateBitCast(thunk, BuildThinFnPtrType(thinTV), "thinfn");
        }
        return builder->CreateBitCast(code, BuildThinFnPtrType(thinTV), "thinfn");
    }

// The forwarder named by a code value: direct, through a pointer cast, or as one arm of the
// null-selecting code of a widened runtime thin pointer.
static llvm::Function* ForwarderInCode(llvm::Value* code)
{
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(code))
        {
            if (auto* f = ForwarderInCode(sel->getTrueValue())) return f;
            return ForwarderInCode(sel->getFalseValue());
        }
        auto* fn = llvm::dyn_cast<llvm::Function>(code->stripPointerCasts());
        return fn != nullptr && fn->getName().starts_with("__cflat_thin_fwd_") ? fn : nullptr;
    }

llvm::Function* LLVMBackend::ClosureForwarderOf(llvm::Value* fatVal)
{
        // Prefer the code value the fat struct was built from (no extract instruction needed).
        llvm::Value* agg = fatVal;
        while (auto* iv = llvm::dyn_cast<llvm::InsertValueInst>(agg))
        {
            if (iv->getNumIndices() == 1 && iv->getIndices()[0] == 0)
                return ForwarderInCode(iv->getInsertedValueOperand());
            agg = iv->getAggregateOperand();
        }
        return ForwarderInCode(builder->CreateExtractValue(fatVal, {0u}, "clo_code_probe"));
    }

bool LLVMBackend::ClosureIsStaticallyNonCapturing(llvm::Value* fatVal)
{
        // A forwarder closure (lowered signature) carries its C-ABI entry in env: that entry IS
        // the thin pointer, so the closure converts to function<> like a non-capturing one.
        if (ClosureForwarderOf(fatVal) != nullptr)
            return true;
        auto* envField = builder->CreateExtractValue(fatVal, {1u}, "closure_env_probe");
        return llvm::isa<llvm::ConstantPointerNull>(envField);
    }

bool LLVMBackend::ClosureValueCanAdaptToSlot(const NamedVariable& value,
        const TypeAndValue& requestedSlot) const
{
        TypeAndValue slot = requestedSlot;
        if (!slot.IsFunctionPointer && !slot.Pointer)
            if (const auto* enc = GetEncodedClosureType(slot.TypeName))
                slot = *enc;
        TypeAndValue source = value.TypeAndValue;
        if (value.HasOriginalArgumentType
            && (source.Rare.get().FuncPtrReturnTypeName.empty() || !source.IsFunctionPointer))
            source = value.OriginalArgumentType;
        bool namedFunction = false;
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value.Primary))
        {
            if (const auto* symbol = FindSymbolForFunction(fn))
            {
                source = FuncPtrSigOfSymbol(*symbol);
                namedFunction = true;
            }
        }
        if (!source.IsFunctionPointer && !source.Pointer)
            if (const auto* enc = GetEncodedClosureType(source.TypeName))
                source = *enc;
        if (source.Rare.get().FuncPtrReturnTypeName.empty()
            || !FuncPtrFewerParamsCanAdapt(source, slot))
            return false;
        bool envKnownFree = value.ClosureEnvKnownFree
            && !value.ClosureEnvProvenanceTainted;
        if (!envKnownFree && !value.ClosureEnvProvenanceTainted && value.Storage != nullptr)
            if (const auto* binding = FindVariableByStorage(value.Storage))
                envKnownFree = binding->ClosureEnvKnownFree
                    && !binding->ClosureEnvProvenanceTainted;
        return namedFunction
            || source.IsThinFnPtr()
            || envKnownFree
            || value.IsExplicitMove;
    }

llvm::Value* LLVMBackend::AdaptClosureValueToSlot(llvm::Value* value,
        NamedVariable& source, const TypeAndValue& requestedSlot)
{
        TypeAndValue slot = requestedSlot;
        if (!slot.IsFunctionPointer && !slot.Pointer)
            if (const auto* enc = GetEncodedClosureType(slot.TypeName))
                slot = *enc;
        TypeAndValue sourceSig = source.TypeAndValue;
        if (source.HasOriginalArgumentType
            && (sourceSig.Rare.get().FuncPtrReturnTypeName.empty() || !sourceSig.IsFunctionPointer))
            sourceSig = source.OriginalArgumentType;
        if (sourceSig.Rare.get().FuncPtrReturnTypeName.empty() && !sourceSig.Pointer)
            if (const auto* enc = GetEncodedClosureType(sourceSig.TypeName))
                sourceSig = *enc;
        auto* namedFn = llvm::dyn_cast_or_null<llvm::Function>(value);
        if (namedFn == nullptr)
            namedFn = llvm::dyn_cast_or_null<llvm::Function>(source.Primary);
        if (namedFn != nullptr)
        {
            if (const auto* symbol = FindSymbolForFunction(namedFn))
                sourceSig = FuncPtrSigOfSymbol(*symbol);
        }
        if (!ClosureValueCanAdaptToSlot(source, slot))
            return value;
        if (sourceSig.Rare.get().FuncPtrReturnTypeName.empty())
            return value;

        llvm::Value* innerValue = value != nullptr ? value : source.Primary;
        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(innerValue))
            innerValue = WrapBareValueAsFatStruct(fn);
        else if (innerValue != nullptr && innerValue->getType()->isPointerTy()
            && sourceSig.IsThinFnPtr())
            innerValue = WidenThinToFat(innerValue, sourceSig);
        auto* closureTy = GetClosureFatPtrType();
        if (innerValue == nullptr || innerValue->getType() != closureTy)
            return value;

        const std::string adapterName = "__closure_adapter_" + CreateAnonFunctionName();
        auto* envTy = llvm::StructType::create(*context, { closureTy }, adapterName + ".env");
        llvm::Function* cleanup = GenerateClosureCaptureCleanup(
            adapterName + ".cleanup", envTy, { { 0u, "__closure_fat_ptr" } });
        llvm::Function* envNew = GetFunction("__closure_env_new");
        if (envNew == nullptr)
            LogErrorMessage("cannot adapt this Lambda<> value: closure environment allocation is unavailable");

        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        TypeAndValue returnTV;
        std::vector<TypeAndValue> slotParams;
        UnpackFuncPtrSignature(slot, returnTV, slotParams);
        std::vector<TypeAndValue> adapterParams;
        adapterParams.reserve(slotParams.size() + 1);
        for (size_t i = 0; i < slotParams.size(); ++i)
        {
            slotParams[i].VariableName = "__adapter_arg_" + std::to_string(i);
            adapterParams.push_back(slotParams[i]);
        }
        TypeAndValue envParam;
        envParam.TypeName = "void";
        envParam.Pointer = true;
        envParam.VariableName = "__adapter_env";
        adapterParams.push_back(envParam);

        BuilderStateGuard savedState(this);
        auto* adapter = CreateFunctionDefinition(adapterName, returnTV, adapterParams);
        InitializeBlock(&adapter->front(), false);
        auto envArg = GetFunctionArgument("__adapter_env");
        auto* envArgValue = LoadArgStorage(envArg);
        auto* adapterEnvBase = builder->CreateBitCast(envArgValue, cflat_llvm::PointerTo(envTy));
        auto* innerPtr = builder->CreateStructGEP(envTy, adapterEnvBase, 0);
        auto* inner = builder->CreateLoad(closureTy, innerPtr, "adapter_inner");

        std::vector<llvm::Value*> callArgs;
        std::vector<NamedVariable> callArgNVs;
        callArgs.reserve(sourceSig.Rare.get().FuncPtrParams.size());
        callArgNVs.reserve(sourceSig.Rare.get().FuncPtrParams.size());
        for (size_t i = 0; i < sourceSig.Rare.get().FuncPtrParams.size(); ++i)
        {
            auto arg = GetFunctionArgument(adapterParams[i].VariableName);
            auto* argValue = LoadArgStorage(arg);
            if (argValue == nullptr)
                LogErrorMessage("cannot form a Lambda<> arity adapter parameter value");
            callArgs.push_back(argValue);
            callArgNVs.push_back(arg);
        }
        sourceSig.TypeName = "__closure_fat_ptr";
        sourceSig.IsFunctionPointer = true;
        sourceSig.VariableName = adapterName;
        ApplyFuncPtrSinkTransfer(adapterName, sourceSig.Rare.get().FuncPtrParams, callArgNVs, true);
        auto* result = CreateIndirectCall(sourceSig, inner, callArgs, &callArgNVs);
        ApplyFuncPtrSinkTransfer(adapterName, sourceSig.Rare.get().FuncPtrParams, callArgNVs, false);
        CreateReturnCall(result);
        RunDeferredEndOfBodyChecks(adapter);
        if (!stackNamedVariable.empty())
            stackNamedVariable.pop_back();
        savedState.restore();

        auto* adapterCode = builder->CreateBitCast(adapter, i8PtrTy, "closure_adapter_code");
        auto* innerCode = builder->CreateExtractValue(innerValue, { 0u }, "adapter_source_code");
        auto* nullCode = llvm::ConstantPointerNull::get(i8PtrTy);
        auto* sourceIsNull = builder->CreateICmpEQ(innerCode, nullCode, "adapter_source_is_null");
        auto* outerFunction = builder->GetInsertBlock()->getParent();
        auto* nullBlock = llvm::BasicBlock::Create(*context, adapterName + ".null", outerFunction);
        auto* allocateBlock = llvm::BasicBlock::Create(*context, adapterName + ".allocate", outerFunction);
        auto* mergeBlock = llvm::BasicBlock::Create(*context, adapterName + ".merge", outerFunction);
        builder->CreateCondBr(sourceIsNull, nullBlock, allocateBlock);
        builder->SetInsertPoint(nullBlock);
        builder->CreateBr(mergeBlock);
        builder->SetInsertPoint(allocateBlock);
        auto* cleanupArg = cleanup != nullptr
            ? static_cast<llvm::Value*>(builder->CreateBitCast(cleanup, i8PtrTy))
            : static_cast<llvm::Value*>(llvm::ConstantPointerNull::get(i8PtrTy));
        const uint64_t envSize = module->getDataLayout().getTypeAllocSize(envTy);
        auto* taggedEnv = builder->CreateCall(envNew->getFunctionType(), envNew,
            { llvm::ConstantInt::get(builder->getInt64Ty(), envSize), cleanupArg }, "closure_adapter_env");
        auto* envInt = builder->CreatePtrToInt(taggedEnv, builder->getInt64Ty());
        auto* baseInt = builder->CreateAnd(envInt, builder->getInt64(~(uint64_t)1));
        auto* baseI8 = builder->CreateIntToPtr(baseInt, i8PtrTy);
        auto* envBase = builder->CreateBitCast(baseI8, cflat_llvm::PointerTo(envTy));
        builder->CreateStore(innerValue, builder->CreateStructGEP(envTy, envBase, 0));
        builder->CreateBr(mergeBlock);
        builder->SetInsertPoint(mergeBlock);
        auto* outerCode = builder->CreatePHI(i8PtrTy, 2, "closure_adapter_code_or_null");
        outerCode->addIncoming(nullCode, nullBlock);
        outerCode->addIncoming(adapterCode, allocateBlock);
        auto* outerEnv = builder->CreatePHI(i8PtrTy, 2, "closure_adapter_env_or_null");
        outerEnv->addIncoming(nullCode, nullBlock);
        outerEnv->addIncoming(taggedEnv, allocateBlock);
        if (source.IsExplicitMove && source.Storage != nullptr)
        {
            builder->CreateStore(llvm::ConstantAggregateZero::get(closureTy), source.Storage);
            if (!source.CallerName.empty() && source.FieldName.empty() && !source.IsElementAccess)
                MarkVariableExplicitlyMovedNull(source.CallerName);
            lastOwningResult = true;
        }
        UnregisterOwnedClosureTemp(innerValue);
        llvm::Value* fat = llvm::UndefValue::get(closureTy);
        fat = builder->CreateInsertValue(fat, outerCode, { 0u });
        fat = builder->CreateInsertValue(fat, outerEnv, { 1u });
        RegisterOwnedClosureTemp(fat);
        source.Primary = fat;
        source.Storage = nullptr;
        source.BaseType = closureTy;
        source.TypeAndValue = slot;
        source.TypeAndValue.TypeName = "__closure_fat_ptr";
        source.IsRvalue = true;
        source.IsExplicitMove = false;
        source.ClosureEnvKnownFree = false;
        source.ClosureEnvProvenanceTainted = true;
        source.CallerName.clear();
        source.FieldName.clear();
        return fat;
    }

std::string LLVMBackend::DescribeCapturingClosureToThin(const std::vector<std::string>& captureNames) const
{
        if (captureNames.empty())
            return "a closure that may carry captured state cannot become a C function pointer "
                   "'function<T>'; call .toFunction() instead (it returns the code pointer when the "
                   "closure does not capture, or null when it does), or use Lambda<T> to keep the captures.";
        const size_t count = captureNames.size();
        const size_t shown = count < 5 ? count : 5;
        std::string list;
        for (size_t k = 0; k < shown; k++) { if (k != 0) list += ", "; list += captureNames[k]; }
        std::string more = count > shown ? std::format(", ... (and {} more)", count - shown) : "";
        return std::format(
            "a capturing lambda cannot become a C function pointer 'function<T>': it captured {} {} "
            "[{}{}]. Use Lambda<T> to keep the captures, or call .toFunction() (which returns null when "
            "the closure captures).",
            count, (count == 1 ? "variable" : "variables"), list, more);
    }

llvm::Value* LLVMBackend::EmitFuncToFunctionLowering(llvm::Value* fatVal, const TypeAndValue& thinTV)
{
        auto* code     = builder->CreateExtractValue(fatVal, {0u}, "clo_code");
        auto* env      = builder->CreateExtractValue(fatVal, {1u}, "clo_env");
        auto* thinTy   = llvm::cast<llvm::PointerType>(BuildThinFnPtrType(thinTV));
        auto* codeThin = builder->CreateBitCast(code, thinTy, "thinfn");
        auto* nullThin = llvm::ConstantPointerNull::get(thinTy);
        auto* i8PtrTy  = cflat_llvm::PointerTo(builder->getInt8Ty());
        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(thinTV, ret, params);
        AbiRecipe cAbi;
        if (ThinFnPtrUsesCAbi(ret, params, cAbi))
        {
            // Lowered signature: a C-ABI entry exists only for a widened thin pointer, whose code
            // is this signature's forwarder and whose env is the C pointer. Other runtime code has
            // no C-ABI entry (see the report): such a closure yields null.
            auto* fwdI8 = builder->CreateBitCast(GetOrCreateThinToFatForwarder(ret, params, cAbi),
                                                 i8PtrTy, "fwd_i8");
            auto* isFwd = builder->CreateICmpEQ(code, fwdI8, "is_fwd");
            auto* envThin = builder->CreateBitCast(env, thinTy, "env_thin");
            return builder->CreateSelect(isFwd, envThin, nullThin, "tofn_abi");
        }
        auto* envNull  = builder->CreateICmpEQ(env, llvm::ConstantPointerNull::get(i8PtrTy), "env_isnull");
        llvm::Value* plain = builder->CreateSelect(envNull, codeThin, nullThin, "tofn");
        // SINKOWN A2: a widened 'function<move T*()>' keeps its thin pointer in env (raw-count forwarder).
        if (ReturnCarriesRawArrayCount(ret))
            if (auto* fwd = GetOrCreateThinRawCountForwarder(ret, params))
            {
                auto* isFwd = builder->CreateICmpEQ(code, builder->CreateBitCast(fwd, i8PtrTy), "is_fwd_rc");
                return builder->CreateSelect(isFwd, builder->CreateBitCast(env, thinTy, "env_thin"), plain, "tofn_rc");
            }
        return plain;
    }

llvm::Value* LLVMBackend::CoerceToFuncPtrReturn(llvm::Value* val, const TypeAndValue& retTV,
        const NamedVariable& returnNV)
{
        bool valIsStruct = val->getType()->isStructTy();   // fat closure value
        // A bare overloaded function already has a provisional first symbol in `val`. Select it
        // against the declared return signature before applying function-pointer safety checks.
        if (llvm::isa<llvm::Function>(val) && !returnNV.CallerName.empty())
        {
            auto overloads = functionTable.find(ResolveQualifiedName(returnNV.CallerName));
            if (overloads != functionTable.end() && overloads->second.size() > 1)
            {
                int expectedCount = (int)retTV.Rare.get().FuncPtrParams.size();
                if (auto* correctFn = GetFunctionForFuncPtr(returnNV.CallerName, expectedCount,
                        &retTV.Rare.get().FuncPtrParams, &retTV, /*compareReturnOwnership*/ true))
                    val = correctFn;
            }
            // A single named function has no overload to re-select, but its signature is part of
            // its type: refused as the declaration and assignment sites refuse it (return follows
            // the assignment rules). The bind rule is the one GetFunctionForFuncPtr applies.
            else if (overloads != functionTable.end() && overloads->second.size() == 1)
            {
                const TypeAndValue onlySig = FuncPtrSigOfSymbol(overloads->second.front());
                if (std::string why = DescribeFuncPtrVariadicMismatch(retTV, onlySig); !why.empty())
                    LogRawError(why);
                else if (std::string why2 = DescribeFuncPtrBindMismatch(
                             returnNV.CallerName, onlySig, retTV, /*compareReturnOwnership*/ true);
                         !why2.empty())
                    LogRawError(why2);
            }
        }
        // Same alias-param door as the declaration and argument sites: a named function whose
        // by-value `alias` param rides a reference ABI has no function-pointer spelling.
        if (auto* fnVal = llvm::dyn_cast<llvm::Function>(val))
            if (const FunctionSymbol* fnSym = FindSymbolForFunction(fnVal))
            {
                const std::string& functionName = returnNV.CallerName.empty()
            ? fnSym->UniqueName : returnNV.CallerName.get();
                RejectExternMoveCountFuncPtrBind(functionName, *fnSym, &retTV);
                RejectAliasParamFuncPtrBind(
                    functionName, *fnSym);
            }
        if (retTV.IsThinFnPtr())
        {
            if (auto* fn = llvm::dyn_cast<llvm::Function>(val)) return MakeThinFnPtrValue(fn, retTV);
            if (valIsStruct)
            {
                // Fat closure returned as thin function<T>: only safe when provably non-capturing.
                // A capturing closure has no C-ABI representation, so reject it instead of dropping
                // the env (which yields a thin ptr that reads freed/absent captures when called).
                if (ClosureIsStaticallyNonCapturing(val)) return CoerceClosureFatToThin(val, retTV);
                LogRawError(DescribeCapturingClosureToThin({}));
                return llvm::UndefValue::get(BuildThinFnPtrType(retTV));
            }
            CheckClosureReturnProvenance(val, returnNV, /*thin=*/true);
            return builder->CreateBitCast(val, BuildThinFnPtrType(retTV), "thinret");
        }
        // Same widening the call paths use, behind the same provenance gate. Fat closure values
        // are not pointer-typed, so the gate below is a no-op for them.
        CheckClosureReturnProvenance(val, returnNV, /*thin=*/false);
        return WidenBareOrThinToClosureFat(val, retTV);
    }

std::string LLVMBackend::CAbiSignatureKey(const TypeAndValue& ret,
    const std::vector<TypeAndValue>& params) const
{
        // Ownership, the hidden raw-array count and alias each change the lowered arity or slot.
        auto flags = [this](const TypeAndValue& tv) {
            return std::string(tv.IsMove ? "m" : "-")
                + (ParameterCarriesRawArrayCount(tv) ? "c" : "-")
                + (tv.IsAlias ? "a" : "-");
        };
        std::string key = FunctionPointerAbiKey(ret, params) + "|" + flags(ret);
        for (const auto& p : params) key += "|" + flags(p);
        return key;
    }

// The type a fat closure's code field is called with: the natural ABI with env after the params
// (before a hidden return count). A C++ class goes by address and returns through a leading sret.
llvm::FunctionType* LLVMBackend::GetClosureCodeType(const TypeAndValue& ret,
    const std::vector<TypeAndValue>& params, std::vector<bool>& classByAddress, bool& classSret)
{
        auto* natural = GetFunctionType(ret, params, false, false);
        const bool retCount = ReturnCarriesRawArrayCount(ret);
        std::vector<llvm::Type*> codeParams;
        const unsigned naturalCount = natural->getNumParams();
        for (unsigned i = 0; i < naturalCount; ++i)
        {
            if (retCount && i + 1 == naturalCount) break;
            codeParams.push_back(natural->getParamType(i));
        }
        codeParams.push_back(cflat_llvm::PointerTo(builder->getInt8Ty()));   // env
        if (retCount)
            codeParams.push_back(natural->getParamType(naturalCount - 1));
        classByAddress.assign(params.size(), false);
        for (size_t i = 0, at = 0; i < params.size(); ++i)
        {
            const TypeAndValue& p = params[i];
            if (!p.Pointer && !p.IsAlias
                && (IsForeignNontrivialCxxClass(p.TypeName) || HasForeignNontrivialCxxField(p.TypeName)))
            {
                classByAddress[i] = true;
                codeParams[at] = cflat_llvm::PointerTo(GetType(p));
            }
            at += ParameterCarriesRawArrayCount(p) ? 2 : 1;
        }
        classSret = !ret.Pointer && !ret.IsAlias && ReturnsViaSretAbi(ret.TypeName);
        llvm::Type* codeRetTy = natural->getReturnType();
        if (classSret)
        {
            codeParams.insert(codeParams.begin(), cflat_llvm::PointerTo(GetType(ret)));
            codeRetTy = builder->getVoidTy();
        }
        return llvm::FunctionType::get(codeRetTy, codeParams, false);
}

/*
 * The C++ __cflat_closure<> object calls its code_ by the C++ ABI, but a CFlat closure body takes
 * a by-value class as a first-class value. Where the two differ, emit `entry(cxxArgs..., env, code)`
 * (the reverse ABI thunk over a trampoline that calls code) and return its symbol. "" = direct call.
 */
std::string LLVMBackend::GetOrCreateCxxClosureAbiEntry(const std::string& signature,
    const TypeAndValue& ret, const std::vector<TypeAndValue>& params)
{
        TypeAndValue voidPointer;
        voidPointer.TypeName = "void";
        voidPointer.Pointer = true;
        // A reference is a pointer on both sides.
        auto shape = [&](const TypeAndValue& tv) {
            if (ParameterIsAliasByPointer(tv) || tv.IsAlias || tv.IsRvalueRef) return voidPointer;
            return tv;
        };
        CxxFunctionPointerAbiPlan plan;
        plan.ret = shape(ret);
        for (const auto& p : params) plan.params.push_back(shape(p));
        const AbiRecipe cxxRecipe = ComputeCxxReturnAbiRecipe(plan.ret, plan.params);
        auto classValue = [&](const TypeAndValue& tv) {
            return !tv.Pointer && !tv.IsArrayView && IsCxxRecord(tv.TypeName);
        };
        auto nontrivial = [&](const TypeAndValue& tv) {
            return IsForeignNontrivialCxxClass(tv.TypeName) || HasForeignNontrivialCxxField(tv.TypeName);
        };
        // A trivially copyable class takes the C classification, except: Itanium passes an empty class
        // in no register, and MS x64 returns a class that is no C++03 aggregate through sret.
        auto trivialSlot = [&](const TypeAndValue& tv, bool isReturn) {
            AbiSlot slot = isReturn ? ClassifyAbiReturn(tv) : ClassifyAbiParam(tv);
            const CxxClassInfo* info = GetCxxClassInfo(tv.TypeName);
            if (info == nullptr) return slot;
            if (!targetWindows_ && info->isEmptyRecord)
            {
                slot = AbiSlot{};
                slot.kind = AbiSlot::Ignore;
            }
            else if (targetWindows_ && isReturn && slot.kind == AbiSlot::CoerceToInt
                     && (!info->isAggregate || info->hasBases || !info->hasTrivialCopyAssign))
                slot.kind = AbiSlot::SRetReturn;
            return slot;
        };
        bool differs = false;
        if (const AbiRecipe* planned = CxxSignaturePlanRecipe(ret, params))
        {
            // clang's arrangement of this function type (the thin function<> one, too).
            plan.recipe = *planned;
            differs = plan.recipe.hasLowering;
        }
        else
        {
            if (const std::string slot = CxxRefusedCallbackClass(plan.ret, plan.params); !slot.empty())
            {
                RefuseUnplannedCxxCallback(slot);
                return {};
            }
            if (classValue(plan.ret))
            {
                if (nontrivial(plan.ret)) plan.recipe.retSlot = cxxRecipe.retSlot;
                else
                {
                    plan.recipe.retSlot = trivialSlot(plan.ret, true);
                    differs = plan.recipe.retSlot.kind != AbiSlot::Direct;
                }
            }
            plan.recipe.paramSlots.resize(plan.params.size());
            for (size_t i = 0; i < plan.params.size(); ++i)
            {
                if (!classValue(plan.params[i])) continue;
                if (nontrivial(plan.params[i]))
                {
                    if (i < cxxRecipe.paramSlots.size()) plan.recipe.paramSlots[i] = cxxRecipe.paramSlots[i];
                    continue;
                }
                plan.recipe.paramSlots[i] = trivialSlot(plan.params[i], false);
                differs = differs || plan.recipe.paramSlots[i].kind != AbiSlot::Direct;
            }
        }
        if (!differs) return {};

        // Keyed on the C++ signature (one closure class per C++ type) plus the hidden counts.
        std::string signatureKey = signature + (ReturnCarriesRawArrayCount(ret) ? "c" : "-");
        for (const auto& p : params) signatureKey += ParameterCarriesRawArrayCount(p) ? "c" : "-";
        const std::string name = "__cflat_closure_abi_"
            + std::to_string(llvm::xxh3_64bits(llvm::StringRef(signatureKey)));
        if (module->getFunction(name) != nullptr) return name;

        std::vector<bool> classByAddress;
        bool classSret = false;
        auto* codeTy = GetClosureCodeType(ret, params, classByAddress, classSret);
        // The trampoline takes the code pointer right after env.
        std::vector<llvm::Type*> trampParams(codeTy->param_begin(), codeTy->param_end());
        const unsigned codeIndex = codeTy->getNumParams() - (ReturnCarriesRawArrayCount(ret) ? 1u : 0u);
        trampParams.insert(trampParams.begin() + codeIndex, cflat_llvm::PointerTo(builder->getInt8Ty()));
        auto* tramp = llvm::Function::Create(
            llvm::FunctionType::get(codeTy->getReturnType(), trampParams, false),
            llvm::Function::InternalLinkage, name + "_tramp", *module);
        tramp->setUWTableKind(llvm::UWTableKind::Default);
        AbiRecipe resultOnly;
        if (classSret)
        {
            resultOnly = ComputeCxxReturnAbiRecipe(ret, {});
            ApplyAbiAttributes(tramp, resultOnly);
        }
        auto savedIP = builder->saveIP();
        builder->SetInsertPoint(llvm::BasicBlock::Create(*context, "entry", tramp));
        std::vector<llvm::Value*> callArgs;
        for (unsigned i = 0; i < tramp->arg_size(); ++i)
            if (i != codeIndex) callArgs.push_back(tramp->getArg(i));
        auto* code = builder->CreateBitCast(tramp->getArg(codeIndex), cflat_llvm::PointerTo(codeTy), "closure_code");
        auto* call = builder->CreateCall(codeTy, code, callArgs);
        if (classSret) ApplyAbiCallAttributes(call, resultOnly);
        if (codeTy->getReturnType()->isVoidTy()) builder->CreateRetVoid();
        else builder->CreateRet(call);
        builder->restoreIP(savedIP);

        plan.params.push_back(voidPointer);   // env
        plan.params.push_back(voidPointer);   // code
        // C++ passes no raw-array counts: the thunk hands the body the unknown-count sentinel.
        plan.recipe.paramSlots.resize(plan.params.size());
        plan.recipe.hasLowering = true;
        auto* entry = GetOrCreateReverseAbiFunctionThunk(tramp, plan, name, true);
        if (entry == nullptr) return {};
        // weak_odr: one definition survives however many CFlat modules emitted it.
        entry->setLinkage(llvm::Function::WeakODRLinkage);
        return name;
}

// Natural-ABI entry for a thin C-ABI pointer of signature (ret, params). A fat closure calls its
// code with the natural ABI and its env last, so this forwarder takes the C pointer from the env
// slot and calls it with the lowered recipe. One forwarder per signature, shared by every widen.
llvm::Function* LLVMBackend::GetOrCreateThinToFatForwarder(const TypeAndValue& ret,
    const std::vector<TypeAndValue>& params, const AbiRecipe& cAbi)
{
        std::string key = "__cflat_thin_fwd_" + CAbiSignatureKey(ret, params);
        for (char& c : key)
            if (!std::isalnum((unsigned char)c) && c != '_' && c != '$') c = '_';

        auto* natural = GetFunctionType(ret, params, false, false);
        const bool retCount = ReturnCarriesRawArrayCount(ret);
        std::vector<bool> classByAddress;
        bool classSret = false;
        auto* fwdTy = GetClosureCodeType(ret, params, classByAddress, classSret);
        // Reuse only an entry of the SAME type: a key collision must never hand back a forwarder
        // whose hidden counts differ from the caller's.
        if (llvm::Function* existing = module->getFunction(key))
        {
            if (existing->getFunctionType() != fwdTy)
            {
                LogErrorMessage("internal: thin-to-fat forwarder key '{}' names a different signature",
                                { key });
                return nullptr;   // unreachable: LogError above does not return
            }
            return existing;
        }
        auto* fwd = llvm::Function::Create(fwdTy, llvm::Function::InternalLinkage, key, *module);
        if (classSret)
        {
            // The fat caller passes the class result slot as sret (x8 on AArch64).
            AbiRecipe resultOnly = ComputeCxxReturnAbiRecipe(ret, {});
            ApplyAbiAttributes(fwd, resultOnly);
        }

        auto savedIP = builder->saveIP();
        auto* entry = llvm::BasicBlock::Create(*context, "entry", fwd);
        builder->SetInsertPoint(entry);
        auto& b = *builder;

        std::vector<llvm::Value*> values;
        std::vector<llvm::Value*> counts;
        std::vector<llvm::Value*> addresses(params.size(), nullptr);
        unsigned argIdx = 0;
        llvm::Value* classDest = classSret ? fwd->getArg(argIdx++) : nullptr;
        for (size_t i = 0; i < params.size(); ++i)
        {
            llvm::Value* value = fwd->getArg(argIdx++);
            // A class the C side takes indirectly keeps its address; a register slot takes its
            // bytes (the caller gave the object up: the callee destroys it).
            if (classByAddress[i])
            {
                if (i < cAbi.paramSlots.size() && cAbi.paramSlots[i].kind == AbiSlot::ByVal)
                    addresses[i] = value;
                else if (i < cAbi.paramSlots.size() && cAbi.paramSlots[i].kind != AbiSlot::Ignore)
                    value = b.CreateLoad(GetType(params[i]), value, "fwd.class");
            }
            // The natural signature passes an in-place param by address; the C side takes its value.
            else if (ParameterUsesInPlaceStorage(params[i]) && value->getType()->isPointerTy())
                value = b.CreateLoad(GetType(params[i]), value, "fwd.inplace");
            values.push_back(value);
            counts.push_back(ParameterCarriesRawArrayCount(params[i]) ? fwd->getArg(argIdx++) : nullptr);
        }
        llvm::Value* cPtr = fwd->getArg(argIdx++);
        llvm::Value* rcount = retCount ? fwd->getArg(argIdx) : nullptr;

        // An in-place param crosses the C ABI by value: the natural forwarder hands over the slot's
        // contents, and the reverse thunk on the far side materializes its own slot.
        auto* cFnTy = BuildExternFunctionType(ret, params, false, cAbi);
        auto* fnPtr = b.CreateBitCast(cPtr, cflat_llvm::PointerTo(cFnTy), "fwd_cfn");
        std::vector<llvm::Value*> loweredArgs;
        llvm::Value* sretSlot = nullptr;
        if (cAbi.retSlot.kind == AbiSlot::SRetReturn && classDest != nullptr)
            loweredArgs.push_back(sretSlot = classDest);
        else if (cAbi.retSlot.kind == AbiSlot::SRetReturn)
        {
            auto* slot = b.CreateAlloca(cAbi.retSlot.structTy, nullptr, "fwd.sret");
            RaiseAllocaAlignment(slot, (GetEffectiveAlignmentForType(
                llvm::cast<llvm::StructType>(cAbi.retSlot.structTy)->getName().str(),
                cAbi.retSlot.structTy)));
            sretSlot = slot;
            loweredArgs.push_back(sretSlot);
        }
        LowerAbiArgs(cAbi, values, &addresses, &counts, loweredArgs);
        if (cAbi.retCountParam)
            loweredArgs.push_back(rcount);
        auto* call = b.CreateCall(cFnTy, fnPtr, loweredArgs);
        ApplyAbiCallAttributes(call, cAbi);
        // A caller extends narrow integers for a clang -O2 C callee, by the declared type.
        std::vector<std::pair<unsigned, TypeAndValue>> loweredExt;
        unsigned lowIdx = sretSlot != nullptr ? 1u : 0u;
        for (size_t i = 0; i < params.size() && i < cAbi.paramSlots.size(); ++i)
        {
            const AbiSlot& s = cAbi.paramSlots[i];
            if (s.kind == AbiSlot::Direct)
                loweredExt.emplace_back(lowIdx, params[i]);
            lowIdx += SlotLLVMParamCount(s);
        }
        ApplyNarrowIntExtCallAttrs(call, loweredExt, &ret);
        if (classSret)
        {
            if (sretSlot == nullptr && cAbi.retSlot.kind != AbiSlot::Ignore)
                b.CreateStore(DecodeAbiRegisterReturn(cAbi, call), classDest);
            b.CreateRetVoid();
        }
        else if (natural->getReturnType()->isVoidTy())
            b.CreateRetVoid();
        else if (sretSlot != nullptr)
            b.CreateRet(b.CreateLoad(cAbi.retSlot.structTy, sretSlot));
        else if (cAbi.retSlot.kind == AbiSlot::Ignore)
            // An empty result has no register (clang): the C++ caller owns the object, so the
            // natural side receives an undef value of its empty type.
            b.CreateRet(llvm::UndefValue::get(natural->getReturnType()));
        else
            b.CreateRet(DecodeAbiRegisterReturn(cAbi, call));
        builder->restoreIP(savedIP);
        return fwd;
    }

// sigTV: the function<>/Lambda<> type whose signature the thin pointer carries.
llvm::Value* LLVMBackend::WidenThinToFat(llvm::Value* thinPtr, const TypeAndValue& sigTV)
{
        auto* i8PtrTy   = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* codeI8    = builder->CreateBitCast(thinPtr, i8PtrTy, "thin_code_i8");
        llvm::Value* envI8 = llvm::ConstantPointerNull::get(i8PtrTy);
        TypeAndValue ret;
        std::vector<TypeAndValue> params;
        UnpackFuncPtrSignature(sigTV, ret, params);
        AbiRecipe cAbi;
        if (ThinFnPtrUsesCAbi(ret, params, cAbi))
        {
            // Lowered signature: the thin pointer is a C-ABI entry, so the fat code is the
            // natural forwarder and the env slot carries the C pointer it calls.
            // A null thin pointer widens to the null closure ({null, null}), not {forwarder, null}:
            // the code field decides null, so a null C pointer must leave it null.
            auto* fwdI8 = builder->CreateBitCast(GetOrCreateThinToFatForwarder(ret, params, cAbi),
                                                 i8PtrTy, "thin_fwd_i8");
            auto* isNull = builder->CreateICmpEQ(thinPtr,
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(thinPtr->getType())),
                "thin_is_null");
            codeI8 = builder->CreateSelect(isNull, llvm::ConstantPointerNull::get(i8PtrTy), fwdI8, "thin_code_sel");
            envI8  = builder->CreateBitCast(thinPtr, i8PtrTy, "thin_env_i8");
        }
        else if (ReturnCarriesRawArrayCount(ret))
        {
            // SINKOWN A2: the thin pointer's hidden return count is its LAST argument, where the fat
            // convention passes env. Route through a forwarder; env carries the thin pointer.
            auto* fwd = GetOrCreateThinRawCountForwarder(ret, params);
            if (fwd == nullptr) return llvm::UndefValue::get(GetClosureFatPtrType());
            auto* fwdI8 = builder->CreateBitCast(fwd, i8PtrTy, "thin_cnt_fwd_i8");
            auto* isNull = builder->CreateICmpEQ(thinPtr,
                llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(thinPtr->getType())),
                "thin_is_null");
            codeI8 = builder->CreateSelect(isNull, llvm::ConstantPointerNull::get(i8PtrTy), fwdI8, "thin_code_sel");
            envI8  = builder->CreateBitCast(thinPtr, i8PtrTy, "thin_env_i8");
        }
        auto* closureTy = GetClosureFatPtrType();
        llvm::Value* fat = llvm::UndefValue::get(closureTy);
        fat = builder->CreateInsertValue(fat, codeI8,  {0u});
        fat = builder->CreateInsertValue(fat, envI8, {1u});
        return fat;
    }

// SINKOWN A2: fwd(params..., env, retCount) calls the thin pointer in env as thin(params..., retCount).
// The "__cflat_thin_fwd_" prefix makes ClosureForwarderOf treat env as the thin pointer itself.
llvm::Function* LLVMBackend::GetOrCreateThinRawCountForwarder(const TypeAndValue& ret,
    const std::vector<TypeAndValue>& params)
{
        std::string key = "__cflat_thin_fwd_rc_" + CAbiSignatureKey(ret, params);
        for (char& c : key)
            if (!std::isalnum((unsigned char)c) && c != '_' && c != '$') c = '_';
        auto* natural = GetFunctionType(ret, params, false, false);
        const unsigned naturalCount = natural->getNumParams();
        if (naturalCount == 0) return nullptr;
        auto* i8PtrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Type*> fwdParams(natural->param_begin(), natural->param_begin() + naturalCount - 1);
        fwdParams.push_back(i8PtrTy);   // env: the thin pointer
        fwdParams.push_back(natural->getParamType(naturalCount - 1));
        auto* fwdTy = llvm::FunctionType::get(natural->getReturnType(), fwdParams, false);
        if (llvm::Function* existing = module->getFunction(key))
            return existing->getFunctionType() == fwdTy ? existing : nullptr;
        auto* fwd = llvm::Function::Create(fwdTy, llvm::Function::InternalLinkage, key, *module);
        auto savedIP = builder->saveIP();
        auto* entry = llvm::BasicBlock::Create(*context, "entry", fwd);
        builder->SetInsertPoint(entry);
        std::vector<llvm::Value*> callArgs;
        for (unsigned i = 0; i + 1 < naturalCount; ++i)
            callArgs.push_back(fwd->getArg(i));
        callArgs.push_back(fwd->getArg(naturalCount));
        auto* target = builder->CreateBitCast(fwd->getArg(naturalCount - 1),
            cflat_llvm::PointerTo(natural), "fwd_thin");
        auto* call = builder->CreateCall(natural, target, callArgs);
        if (natural->getReturnType()->isVoidTy()) builder->CreateRetVoid();
        else builder->CreateRet(call);
        builder->restoreIP(savedIP);
        return fwd;
}

llvm::Value* LLVMBackend::WrapBareValueAsFatStruct(llvm::Function* original)
{
        RecordAliasReturnAddressUse(original);
        auto* i8PtrTy  = cflat_llvm::PointerTo(builder->getInt8Ty());
        if (const auto* symbol = FindSymbolForFunction(original);
            symbol != nullptr && symbol->External && symbol->Recipe.hasLowering)
        {
            // A native extern with a lowered signature IS its C-ABI entry: the closure is the
            // forwarder with the extern in env, the same form as a lowered CFlat body. An extern
            // whose LLVM type differs (hidden counts it does not carry) keeps the natural wrapper.
            TypeAndValue ret;
            std::vector<TypeAndValue> params;
            UnpackFuncPtrSignature(FuncPtrSigOfSymbol(*symbol), ret, params);
            AbiRecipe cAbi;
            if (ThinFnPtrUsesCAbi(ret, params, cAbi))
            {
                llvm::Function* cEntry = GetOrCreateNativeExternCAbiEntry(original, *symbol, ret, params, cAbi);
                if (cEntry == nullptr)
                    return llvm::UndefValue::get(GetClosureFatPtrType());
                auto* fwd = GetOrCreateThinToFatForwarder(ret, params, cAbi);
                llvm::Value* fat = llvm::UndefValue::get(GetClosureFatPtrType());
                fat = builder->CreateInsertValue(fat, builder->CreateBitCast(fwd, i8PtrTy), {0u});
                fat = builder->CreateInsertValue(fat, builder->CreateBitCast(cEntry, i8PtrTy), {1u});
                return fat;
            }
            original = GetOrCreateCAbiFunctionThunk(*symbol, FuncPtrSigOfSymbol(*symbol));
        }
        else if (symbol != nullptr && !symbol->External)
        {
            // A lowered CFlat body: the fat code is the natural forwarder and the env slot holds
            // the C-ABI reverse thunk it calls (the same entry a thin function<> value holds).
            TypeAndValue ret;
            std::vector<TypeAndValue> params;
            UnpackFuncPtrSignature(FuncPtrSigOfSymbol(*symbol), ret, params);
            AbiRecipe cAbi;
            if (ThinFnPtrUsesCAbi(ret, params, cAbi))
            {
                CxxFunctionPointerAbiPlan plan{ ret, params, cAbi };
                auto* cEntry = GetOrCreateReverseAbiFunctionThunk(original, plan);
                if (cEntry == nullptr)
                    return llvm::UndefValue::get(GetClosureFatPtrType());
                auto* fwd = GetOrCreateThinToFatForwarder(ret, params, cAbi);
                llvm::Value* fat = llvm::UndefValue::get(GetClosureFatPtrType());
                fat = builder->CreateInsertValue(fat, builder->CreateBitCast(fwd, i8PtrTy), {0u});
                fat = builder->CreateInsertValue(fat, builder->CreateBitCast(cEntry, i8PtrTy), {1u});
                return fat;
            }
        }
        auto* shim     = GetOrCreateFunctionShim(original);
        auto* shimAsI8 = builder->CreateBitCast(shim, i8PtrTy, "shim_i8");
        auto* nullEnv  = llvm::ConstantPointerNull::get(i8PtrTy);
        auto* closureTy = GetClosureFatPtrType();
        llvm::Value* fat = llvm::UndefValue::get(closureTy);
        fat = builder->CreateInsertValue(fat, shimAsI8, {0u});
        fat = builder->CreateInsertValue(fat, nullEnv,  {1u});
        return fat;
    }

bool LLVMBackend::InterfaceInheritsFrom(const std::string& child, const std::string& parent) const
{
        // Most interfaces have no parents: answer those without building the walk state.
        if (!interfaceParents.contains(child)) return false;
        std::vector<std::string> pending{ child };
        std::unordered_set<std::string> visited;
        while (!pending.empty())
        {
            const std::string current = std::move(pending.back());
            pending.pop_back();
            if (!visited.insert(current).second) continue;

            auto it = interfaceParents.find(current);
            if (it == interfaceParents.end()) continue;
            for (const auto& p : it->second)
            {
                if (p == parent) return true;
                pending.push_back(p);
            }
        }
        return false;
    }

bool LLVMBackend::StructImplementsInterface(const std::string& structName, const std::string& ifaceName) const
{
        // Programs exist in both dataStructures (empty shell) and programTable (real data).
        // Check programTable first so program-declared interfaces are found correctly.
        auto progIt = programTable.find(structName);
        if (progIt != programTable.end())
        {
            for (const auto& iface : progIt->second.Interfaces)
            {
                if (iface == ifaceName) return true;
                if (InterfaceInheritsFrom(iface, ifaceName)) return true;
            }
            return false;
        }
        auto structIt = dataStructures.find(structName);
        if (structIt != dataStructures.end())
        {
            for (const auto& iface : structIt->second.Interfaces)
            {
                if (iface == ifaceName) return true;
                if (InterfaceInheritsFrom(iface, ifaceName)) return true;
            }
        }
        return false;
    }

/*
 * Value axis of the array-view parameter gate. A 'T[]' indexes whole elements, so a single value -
 * a class value, an implementor of an interface element, or even a fat 'IA' - is not one element
 * of it; binding it forged a call the verifier rejected (a bare class) or a view over a stack temp
 * that then indexes memory which is not an array. A null constant and a '?:' join name no type and
 * are NOT rejected here: they are null views. A PRIMITIVE source keeps its own rules ('int[] v = 0'
 * is a legal null view), so a non-interface element must be a class/struct of the view's own type.
 * Shared by the direct-call door (CreateOverloadedFunctionCall) and the virtual-dispatch door
 * (CallInterfaceMethod) so both spell the rejection identically.
 */
bool LLVMBackend::RejectValueIntoArrayViewParam(const TypeAndValue& arg,
                                                const TypeAndValue& param)
{
        if (!param.IsArrayView) return false;
        if (arg.Pointer || arg.IsArrayView || arg.ConstArraySize != 0 || arg.TypeName.empty()
            || arg.IsSimd)
            return false;
        // Prove it before rejecting: a plain 'T[]' only sees a class value of its OWN element type
        // here (anything else fails overload resolution before this gate).
        if (!param.IsInterface)
        {
            const std::string argType = ResolveTypeAlias(arg.TypeName);
            if (IsPrimitiveTypeName(argType)) return false;
            if (argType != ResolveTypeAlias(param.TypeName)) return false;
        }
        LogErrorMessage(
            "cannot pass a '{}' value as array-view parameter '{}' ('{}') - a view indexes whole "
            "'{}' elements, so its source must be an array view of '{}' (or a null one), not a "
            "single value",
            { SpellType(*this, arg), param.VariableName, SpellType(*this, param),
              param.TypeName, param.TypeName });
        return true;
    }

std::string LLVMBackend::DescribePointerShapedInterfaceSource(const TypeAndValue& src) const
{
        if (src.TypeName.empty()) return "";
        if (src.IsInterface || src.IsInterfacePointer) return "";
        // A simd element keeps its own spelling: TypeName is only the LANE type, so without this
        // a simd<float,4>[2] source reads as 'float[2]'. Wording only - the arms are unchanged.
        TypeAndValue base = src;
        base.Pointer = false;
        base.ElemPointer = false;
        base.PointerDepth = 0;
        base.IsArrayView = false;
        std::string elem = SpellType(*this, base);
        if (src.IsSimd) elem = std::format("simd<{},{}>", elem, src.SimdLanes);
        // A view of pointers is a view FIRST: `IShape*[]`, not `IShape**`.
        if (src.IsArrayView) return elem + std::string(src.ElemPointer ? 1 : 0, '*') + "[]";
        if (src.ElemPointer) return elem + "**";
        if (src.ConstArraySize != 0) return std::format("{}[{}]", elem, src.ConstArraySize);
        if (src.IsSimd) return elem + " simd vector";
        return "";
    }

std::string LLVMBackend::FormatPointerShapedInterfaceUpcastError(const std::string& shape,
                                                        const std::string& typeName,
                                                        const std::string& interfaceName) const
{
        // A PRIMITIVE element gets its own wording: "index or dereference it first" is useless
        // advice when no value of that element type could ever implement the interface.
        TypeAndValue type;
        type.TypeName = typeName;
        const std::string shownType = SpellType(*this, type);
        TypeAndValue interfaceType;
        interfaceType.TypeName = interfaceName;
        const std::string shownInterface = SpellType(*this, interfaceType);
        if (IsPrimitiveTypeName(ResolveTypeAlias(typeName)))
            return std::format(
                "cannot convert '{}' to interface '{}' - '{}' is a primitive type and can never "
                "implement an interface",
                shape, shownInterface, shownType);
        return std::format(
            "cannot convert '{}' to interface '{}' - only a single instance pointer '{}*' or a "
            "'{}' value can be boxed into an interface fat pointer; index or dereference it first",
            shape, shownInterface, shownType, shownType);
    }

void LLVMBackend::AppendInterfaceFieldOffsetSlots(const std::string& structName, const std::string& ifaceName,
                                         llvm::StructType* structTy,
                                         const std::vector<DeclTypeAndValue>& structFields,
                                         std::vector<llvm::Constant*>& entries)
{
        const auto* ifields = GetInterfaceFields(ifaceName);
        if (ifields == nullptr || ifields->empty()) return;

        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        const llvm::StructLayout* layout = (structTy != nullptr && !structTy->isOpaque())
            ? module->getDataLayout().getStructLayout(structTy) : nullptr;

        for (const auto& f : *ifields)
        {
            size_t idx = 0;
            for (; idx < structFields.size(); idx++)
                if (structFields[idx].VariableName == f.VariableName) break;

            if (idx >= structFields.size() || layout == nullptr)
            {
                entries.push_back(llvm::ConstantPointerNull::get(ptrTy));
                continue;
            }

            uint64_t offset = layout->getElementOffset((unsigned)idx);
            entries.push_back(llvm::ConstantExpr::getIntToPtr(builder->getInt64(offset), ptrTy));
        }
    }

std::string LLVMBackend::InterfaceFieldTypeText(const TypeAndValue& f) const
{
        return SpellType(*this, f);
    }

std::string LLVMBackend::InterfaceMethodTypeText(const TypeAndValue& tv, const std::string& name) const
{
        std::string s;
        if (tv.IsMove)  s += "move ";
        if (tv.IsAdopt) s += "adopt ";
        if (tv.IsAlias) s += "alias ";
        if (tv.IsBond)  s += "bond ";
        s += InterfaceFieldTypeText(tv);
        if (!name.empty()) s += " " + name;
        return s;
    }

void LLVMBackend::VerifyInterfaceFields(const std::string& implName, const std::string& ifaceName,
                               const std::vector<DeclTypeAndValue>& implFields)
{
        const std::string shownImpl = SpellType(*this, TypeAndValue{ .TypeName = implName });
        const std::string shownIface = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
        const auto* ifields = GetInterfaceFields(ifaceName);
        if (ifields == nullptr) return;

        for (const auto& f : *ifields)
        {
            const DeclTypeAndValue* impl = nullptr;
            for (const auto& sf : implFields)
                if (sf.VariableName == f.VariableName) { impl = &sf; break; }

            if (impl == nullptr)
            {
                LogErrorMessage(
                    "class '{}' does not implement interface field '{}::{}' (expected type '{}')",
                    { shownImpl, shownIface, f.VariableName, InterfaceFieldTypeText(f) });
                continue;
            }
            auto interfaceComparableType = [this](const TypeAndValue& tv) {
                if (!tv.Pointer && IsCoreUniqueType(tv.TypeName))
                    return MangledGenericArgument(*this, tv.TypeName);
                return tv.TypeName;
            };
            bool sameComparableType = interfaceComparableType(*impl) == interfaceComparableType(f);
            // A blessed unique<T> is judged by the spelling it desugars from: the interface arm
            // is a fat VALUE, every other arm a pointer.
            auto interfaceUniqueIfaceArm = [this](const TypeAndValue& tv) {
                return !tv.Pointer && IsCoreUniqueType(tv.TypeName)
                    && IsInterfaceType(MangledGenericArgument(*this, tv.TypeName));
            };
            auto interfacePointerShape = [&](const TypeAndValue& tv) {
                if (interfaceUniqueIfaceArm(tv)) return false;
                return tv.Pointer || IsCoreUniqueType(tv.TypeName);
            };
            auto interfaceValueShape = [&](const TypeAndValue& tv) {
                return interfaceUniqueIfaceArm(tv) || tv.IsInterface;
            };
            bool samePointerShape = interfacePointerShape(*impl) == interfacePointerShape(f);
            if (!sameComparableType || !samePointerShape
                || interfaceValueShape(*impl) != interfaceValueShape(f))
            {
                LogErrorMessage(
                    "class '{}' field '{}' has type '{}' but interface '{}' declares it as '{}'",
                    { shownImpl, f.VariableName, InterfaceFieldTypeText(*impl), shownIface,
                      InterfaceFieldTypeText(f) });
            }
            // 'unique' is part of the field contract, not of the field's type: a store through the
            // interface's byte-offset slot reads ownership from the INTERFACE, because dynamic
            // dispatch leaves the concrete type unknown. Both directions of disagreement are heap
            // bugs, so both are rejected - the same uniformity 'push(move T item)' already imposes.
            bool implUnique = impl->IsUnique
                || (!impl->Pointer
                    && IsCoreUniqueType(impl->TypeName));
            bool interfaceUnique = f.IsUnique
                || (!f.Pointer
                    && IsCoreUniqueType(f.TypeName));
            if (implUnique != interfaceUnique)
            {
                if (implUnique)
                    LogErrorMessage(
                        "class '{}' field '{}' is declared '{}' but interface '{}' does not declare "
                        "it '{}' - a store through the interface's field slot would neither free the "
                        "old pointee (it leaks) nor reject a borrow, which the class's synthesized "
                        "destructor then frees. Declare the field '{} {} {}' on interface '{}', or "
                        "drop '{}' from class '{}'.",
                        { shownImpl, f.VariableName, "unique", shownIface, "unique", "unique",
                          InterfaceFieldTypeText(f), f.VariableName, shownIface, "unique", shownImpl });
                else
                    LogErrorMessage(
                        "class '{}' field '{}' is not declared '{}' but interface '{}' declares it "
                        "'{}' - a store through the interface's field slot would free the old pointee, "
                        "which class '{}' does not own. Declare the field '{} {} {}' on class '{}', or "
                        "drop '{}' from interface '{}'.",
                        { shownImpl, f.VariableName, "unique", shownIface, "unique", shownImpl, "unique",
                          InterfaceFieldTypeText(f), f.VariableName, shownImpl, "unique", shownIface });
            }
        }
    }

bool LLVMBackend::InterfaceParamConsumesOwnership(const TypeAndValue& param) const
{
        return param.IsMove || InterfaceParamConsumesByType(param);
    }

bool LLVMBackend::InterfaceParamConsumesByType(const TypeAndValue& param) const
{
        if (param.IsUnique || (!param.Pointer && IsCoreUniqueType(param.TypeName))) return true;
        if (param.Pointer || param.ElemPointer || param.IsAlias || param.IsRvalueRef
            || param.IsCxxRefToPointer || param.CxxConstRef() || param.IsArrayView
            || param.IsFunctionPointer)
            return false;
        return !IsCopyableType(param.TypeName);
    }

bool LLVMBackend::InterfaceMethodContractConforms(const InterfaceMethod& method, const FunctionSymbol& sym) const
{
        for (size_t i = 0; i < method.Parameters.size(); i++)
        {
            const auto& ip = method.Parameters[i];
            const auto& cp = sym.Parameters[i + 1];   // Parameters[0] is the implicit 'this'
            bool cpMove = IsMoveOrCoreUniqueValue(cp) || cp.IsInterfaceSink
                || OwningSinkConsumesConcrete(cp);
            bool ipMove = InterfaceParamConsumesOwnership(ip);
            if (cpMove != ipMove) return false;
            if (cp.IsAdopt != ip.IsAdopt) return false;
            if (cp.IsBond != ip.IsBond) return false;
            if (cp.IsAlias != ip.IsAlias) return false;
        }
        const auto& ir = method.ReturnType;
        const auto& cr = sym.ReturnType;
        bool crMove = IsMoveOrCoreUniqueValue(cr);
        bool irMove = IsMoveOrCoreUniqueValue(ir);
        if (crMove != irMove) return false;
        if (cr.IsAlias != ir.IsAlias) return false;
        if (cr.IsBond != ir.IsBond) return false;
        return true;
    }

bool LLVMBackend::InterfaceReturnTypeMatches(const std::string& structName, const TypeAndValue& declaredRet,
                                             const TypeAndValue& returnedRet) const
{
        // A function type that arrived as a generic argument is known by its encoded name only.
        const auto expanded = [&](const TypeAndValue& type) -> const TypeAndValue& {
            if (!type.Pointer && type.Rare.get().FuncPtrReturnTypeName.empty())
                if (const auto* encoded = GetEncodedClosureType(type.TypeName))
                    return *encoded;
            return type;
        };
        const TypeAndValue& ifaceRet = expanded(declaredRet);
        const TypeAndValue& implRet = expanded(returnedRet);
        // [winrt]: an HRESULT-ABI method returns HResult<T> for a logical T (see FindWinrtMethod).
        if (IsWinrtClass(structName) && IsHResultType(implRet.TypeName)) return true;
        // `long` and `i64` (64-bit targets), an alias and its target are one type.
        const auto canonical = [&](const std::string& name) {
            return CanonicalPointeeTypeName(ResolveTypeAlias(name));
        };
        if (ifaceRet.IsFunctionPointer != implRet.IsFunctionPointer) return false;
        // Function types compare by signature, not by spelling: an alias inside one is no difference.
        std::string from, to;
        if (ifaceRet.IsFunctionPointer
            && (ifaceRet.IsThinFnPtr() != implRet.IsThinFnPtr()
                || !FuncPtrBindReason(implRet, ifaceRet, true).empty()
                || !FuncPtrBindReason(ifaceRet, implRet, true).empty()
                || FuncPtrPointeeConstDiffers(implRet, ifaceRet, from, to)
                || !std::ranges::equal(ifaceRet.Rare.get().FuncPtrParams, implRet.Rare.get().FuncPtrParams,
                                       [](const auto& a, const auto& b) { return a.IsMove == b.IsMove; })))
            return false;
        if (ifaceRet.IsSimd != implRet.IsSimd || ifaceRet.SimdLanes != implRet.SimdLanes) return false;
        // `unique T*` may implement `move T*` (`unique I` `move I`): one owned value, and the caller presets
        // the array count only a `move T*` method writes. The reverse would write through no argument.
        const auto sameOwnedPointer = [&](const TypeAndValue& owner, const TypeAndValue& moved) {
            if (owner.Pointer || owner.IsAlias || !IsCoreUniqueType(owner.TypeName)
                || !moved.IsMove || moved.IsArrayView)
                return false;
            const std::string pointee = canonical(MangledGenericArgument(*this, owner.TypeName));
            return moved.ValuePointerDepth() == (IsInterfaceType(pointee) ? 0 : 1)
                && pointee == canonical(moved.TypeName);
        };
        if (sameOwnedPointer(implRet, ifaceRet)) return true;
        // `K?` of an interface is the same fat value as `K`.
        const auto depth = [&](const TypeAndValue& type) {
            return type.IsNullable && IsInterfaceType(canonical(type.TypeName)) ? 0 : type.ValuePointerDepth();
        };
        return canonical(ifaceRet.TypeName) == canonical(implRet.TypeName)
            && depth(ifaceRet) == depth(implRet)
            && ifaceRet.IsArrayView == implRet.IsArrayView;
}

const LLVMBackend::FunctionSymbol* LLVMBackend::FindInterfaceReturnMismatch(const std::string& structName,
                                                                            const InterfaceMethod& method) const
{
        auto funcIt = functionTable.find(method.Name);
        if (funcIt == functionTable.end()) return nullptr;
        size_t expectedParamCount = 1 + method.Parameters.size();
        for (const auto& sym : funcIt->second)
        {
            if (sym.Parameters.size() != expectedParamCount) continue;
            if (sym.Parameters[0].TypeName != structName || !sym.Parameters[0].Pointer) continue;
            bool paramsMatch = true;
            for (size_t pi = 0; pi < method.Parameters.size(); pi++)
            {
                if (sym.Parameters[1 + pi].TypeName != method.Parameters[pi].TypeName
                    || sym.Parameters[1 + pi].ValuePointerDepth()
                        != method.Parameters[pi].ValuePointerDepth())
                { paramsMatch = false; break; }
            }
            if (paramsMatch && !InterfaceReturnTypeMatches(structName, method.ReturnType, sym.ReturnType))
                return &sym;
        }
        return nullptr;
    }

std::string LLVMBackend::InterfaceReturnTypeText(const TypeAndValue& type) const
{
        std::string text;
        const TypeAndValue* signature = &type;
        if (const auto* encoded = GetEncodedClosureType(type.TypeName);
            encoded != nullptr && type.Rare.get().FuncPtrReturnTypeName.empty())
            signature = encoded;
        if (!signature->Rare.get().FuncPtrReturnTypeName.empty())
            text = (signature->IsThinFnPtr() ? "function<" : "Lambda<") + FuncPtrSpellingOf(*signature, true)
                + ">" + std::string(type.ValuePointerDepth(), '*');
        else if (type.IsSimd)
            text = std::format("simd<{},{}>{}", SpellType(*this, TypeAndValue{ .TypeName = type.TypeName }),
                type.SimdLanes, std::string(type.ValuePointerDepth(), '*'));
        else
        {
            text = InterfaceMethodTypeText(type);
            if (type.IsNullable && text.ends_with('*')) text.back() = '?';
            return text;
        }
        return type.IsAlias ? "alias " + text : text;
    }

void LLVMBackend::ReportInterfaceReturnMismatch(const std::string& structName, const std::string& ifaceName,
                                                const InterfaceMethod& method, const FunctionSymbol& sym) const
{
        // An unknown type in the interface is the cause, not the class.
        const std::string& declared = method.ReturnType.TypeName;
        if (!method.ReturnType.IsFunctionPointer && declared.find_first_of("$<>") == std::string::npos
            && !declared.starts_with("__") && !IsKnownTypeName(ResolveQualifiedName(declared)))
        {
            LogErrorMessage("unknown type '{}'", { declared });
            return;
        }
        std::string params;
        for (const auto& ip : method.Parameters)
        {
            if (!params.empty()) params += ", ";
            params += InterfaceMethodTypeText(ip, ip.VariableName);
        }
        LogErrorMessage("method '{}.{}' returns '{}', but interface '{}' declares '{}'",
            { SpellType(*this, TypeAndValue{ .TypeName = structName }), method.Name,
              InterfaceReturnTypeText(sym.ReturnType), SpellType(*this, TypeAndValue{ .TypeName = ifaceName }),
              std::format("{} {}({})", InterfaceReturnTypeText(method.ReturnType), method.Name, params) });
    }

void LLVMBackend::VerifyInterfaceMethodContract(const std::string& implName, const std::string& ifaceName,
                                       const InterfaceMethod& method, const FunctionSymbol& sym)
{
        const std::string shownImpl = SpellType(*this, TypeAndValue{ .TypeName = implName });
        const std::string shownIface = SpellType(*this, TypeAndValue{ .TypeName = ifaceName });
        for (size_t i = 0; i < method.Parameters.size(); i++)
        {
            const auto& ip = method.Parameters[i];
            const auto& cp = sym.Parameters[i + 1];   // Parameters[0] is the implicit 'this'
            std::string pname = !cp.VariableName.empty() ? cp.VariableName
                              : (!ip.VariableName.empty() ? ip.VariableName
                                                          : std::format("#{}", i + 1));
            // Compare sink-ness: a `unique` type argument makes a by-value parameter a move sink
            // just like `move` (ApplyMoveParamTransfer), so the two spellings must agree.
            bool cpMove = IsMoveOrCoreUniqueValue(cp);
            bool ipMove = IsMoveOrCoreUniqueValue(ip);
            if (cpMove != ipMove)
            {
                if (ipMove)
                    LogErrorMessage(
                        "class '{}' method '{}': parameter '{}' is not declared '{}' but interface "
                        "'{}' declares it '{}' - a call through the interface transfers ownership of "
                        "the argument, so the caller stops freeing it while class '{}' never takes it "
                        "over (the argument leaks). Declare the parameter '{}' on class '{}', or drop "
                        "'{}' from interface '{}'.",
                        { shownImpl, method.Name, pname, "move", shownIface, "move", shownImpl,
                          InterfaceMethodTypeText(ip, pname), shownImpl, "move", shownIface });
                else
                    LogErrorMessage(
                        "class '{}' method '{}': parameter '{}' is declared '{}' but interface '{}' "
                        "does not declare it '{}' - a call through the interface does not transfer "
                        "ownership, so the caller still frees the argument that class '{}' has already "
                        "taken over (a double free). Drop '{}' from class '{}', or declare the "
                        "parameter '{}' on interface '{}'.",
                        { shownImpl, method.Name, pname, "move", shownIface, "move", shownImpl, "move",
                          shownImpl, InterfaceMethodTypeText(cp, pname), shownIface });
            }
            else if (cp.IsAdopt != ip.IsAdopt)
            {
                LogErrorMessage(
                    "class '{}' method '{}': parameter '{}' is declared '{}' but interface '{}' "
                    "declares it '{}' - '{}' is part of the method's contract. Make the two "
                    "declarations agree.",
                    { shownImpl, method.Name, pname, InterfaceMethodTypeText(cp), shownIface,
                      InterfaceMethodTypeText(ip), "adopt" });
            }
            // 'bond' and 'move' are mutually exclusive, so report only the more severe disagreement.
            else if (cp.IsBond != ip.IsBond)
            {
                LogErrorMessage(
                    "class '{}' method '{}': parameter '{}' is declared '{}' but interface '{}' "
                    "declares it '{}' - '{}' is part of the method's contract, and a call through "
                    "the interface reads the contract from the interface, so the borrow the two "
                    "disagree about would go untracked. Make the two declarations agree.",
                    { shownImpl, method.Name, pname, InterfaceMethodTypeText(cp), shownIface,
                      InterfaceMethodTypeText(ip), "bond" });
            }
            else if (cp.IsAlias != ip.IsAlias)
            {
                LogErrorMessage(
                    "class '{}' method '{}': parameter '{}' is declared '{}' but interface '{}' "
                    "declares it '{}' - '{}' makes the parameter a borrow whose destructor is "
                    "suppressed, and a call through the interface reads the contract from the "
                    "interface, so the borrow the two disagree about would go untracked. Make the "
                    "two declarations agree.",
                    { shownImpl, method.Name, pname, InterfaceMethodTypeText(cp), shownIface,
                      InterfaceMethodTypeText(ip), "alias" });
            }
        }

        const auto& ir = method.ReturnType;
        const auto& cr = sym.ReturnType;
        // Sink-ness, matching the parameter check: a `unique` type-argument return owns like `move`.
        bool crMove = IsMoveOrCoreUniqueValue(cr);
        bool irMove = IsMoveOrCoreUniqueValue(ir);
        if (crMove != irMove)
        {
            if (irMove)
                LogErrorMessage(
                    "class '{}' method '{}': the return type is not declared '{}' but interface "
                    "'{}' declares it '{}' - a call through the interface hands the caller an owned "
                    "value to free, while class '{}' returns one it still owns (a double free). "
                    "Declare the return '{}' on class '{}', or drop '{}' from interface '{}'.",
                    { shownImpl, method.Name, "move", shownIface, InterfaceMethodTypeText(ir), shownImpl,
                      InterfaceMethodTypeText(ir), shownImpl, "move", shownIface });
            else
                LogErrorMessage(
                    "class '{}' method '{}': the return type is declared '{}' but interface '{}' "
                    "declares it '{}' - a call through the interface treats the result as a borrow "
                    "and never frees it, while class '{}' hands over ownership (the result leaks). "
                    "Drop '{}' from class '{}', or declare the return '{}' on interface '{}'.",
                    { shownImpl, method.Name, "move", shownIface, InterfaceMethodTypeText(ir), shownImpl,
                      "move", shownImpl, InterfaceMethodTypeText(cr), shownIface });
        }
        if (cr.IsAlias != ir.IsAlias)
        {
            if (ir.IsAlias)
                LogErrorMessage(
                    "class '{}' method '{}': the return type is not declared '{}' but interface "
                    "'{}' declares it '{}' - a call through the interface treats the result as a "
                    "borrow and suppresses its destructor, while class '{}' returns a value the "
                    "caller must destroy (the result leaks). Declare the return '{}' on class '{}', "
                    "or drop '{}' from interface '{}'.",
                    { shownImpl, method.Name, "alias", shownIface, InterfaceMethodTypeText(ir), shownImpl,
                      InterfaceMethodTypeText(ir), shownImpl, "alias", shownIface });
            else
                LogErrorMessage(
                    "class '{}' method '{}': the return type is declared '{}' but interface '{}' "
                    "declares it '{}' - a call through the interface destroys the result at scope "
                    "exit, while class '{}' returns a borrow of storage it still owns (a double "
                        "free). Drop '{}' from class '{}', or declare the return '{}' on interface "
                    "'{}'.",
                    { shownImpl, method.Name, "alias", shownIface, InterfaceMethodTypeText(ir), shownImpl,
                      "alias", shownImpl, InterfaceMethodTypeText(cr), shownIface });
        }
        if (cr.IsBond != ir.IsBond)
        {
            LogErrorMessage(
                "class '{}' method '{}': the return type is declared '{}' but interface '{}' "
                "declares it '{}' - '{}' is part of the return contract, and a call through the "
                "interface reads the contract from the interface, so the borrow the two disagree "
                "about would go untracked. Make the two declarations agree.",
                { shownImpl, method.Name, InterfaceMethodTypeText(cr), shownIface,
                  InterfaceMethodTypeText(ir), "bond" });
        }
    }

/*
 * The vtable slot's implementing function for one concrete type. Shared by both vtable builders
 * and by the interface-dispatch ownership walks, so the "which body does this slot call" answer
 * can never drift between what is emitted and what is analysed.
 */
llvm::Function* LLVMBackend::LookupInterfaceMethodImpl(const std::string& structName,
                                                      const InterfaceMethod& method) const
{
        auto funcIt = functionTable.find(method.Name);
        if (funcIt == functionTable.end()) return nullptr;
        // method.Parameters excludes 'this'; sym.Parameters[0] is 'this'.
        // Match by struct this-pointer and remaining params to distinguish overloads.
        size_t expectedParamCount = 1 + method.Parameters.size();
        llvm::Function* fallback = nullptr;
        for (const auto& sym : funcIt->second)
        {
            if (sym.Parameters.size() != expectedParamCount) continue;
            if (sym.Parameters[0].TypeName != structName || !sym.Parameters[0].Pointer) continue;
            bool paramsMatch = true;
            for (size_t pi = 0; pi < method.Parameters.size(); pi++)
            {
                if (sym.Parameters[1 + pi].TypeName != method.Parameters[pi].TypeName
                    || sym.Parameters[1 + pi].ValuePointerDepth()
                        != method.Parameters[pi].ValuePointerDepth())
                { paramsMatch = false; break; }
            }
            if (!paramsMatch) continue;
            if (!InterfaceReturnTypeMatches(structName, method.ReturnType, sym.ReturnType)) continue;
            // Bind the overload whose ownership contract matches the interface method, so dispatch
            // honors the interface's move/alias/bond spelling regardless of declaration order.
            if (!fallback) fallback = sym.Function;
            if (InterfaceMethodContractConforms(method, sym)) return sym.Function;
        }
        return fallback;
    }

llvm::GlobalVariable* LLVMBackend::GetOrCreateProgramVTable(ProgramData& pd, const std::string& structName, const std::string& ifaceName)
{
        auto it = pd.VTables.find(ifaceName);
        if (it != pd.VTables.end()) return it->second;

        const auto* ifaceMethods = FindInterface(ifaceName);
        if (ifaceMethods == nullptr)
        {
            LogErrorMessage("GetOrCreateProgramVTable: unknown interface '{}'",
                { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }) });
            return nullptr;
        }

        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Constant*> entries;

        if (pd.typeDescriptor == nullptr)
        {
            pd.typeDescriptor = new llvm::GlobalVariable(
                *module, builder->getInt8Ty(), true,
                llvm::GlobalValue::InternalLinkage,
                builder->getInt8(0), structName + "_typedesc");
        }
        entries.push_back(pd.typeDescriptor);

        for (const auto& method : *ifaceMethods)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(structName, method);
            if (fn == nullptr)
            {
                if (const FunctionSymbol* mismatch = FindInterfaceReturnMismatch(structName, method))
                {
                    ReportInterfaceReturnMismatch(structName, ifaceName, method, *mismatch);
                    entries.push_back(llvm::ConstantPointerNull::get(ptrTy));
                    continue;
                }
                LogErrorMessage("GetOrCreateProgramVTable: '{}' does not implement '{}::{}'",
                                { SpellType(*this, TypeAndValue{ .TypeName = structName }),
                                  SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), method.Name });
                entries.push_back(llvm::ConstantPointerNull::get(ptrTy));
            }
            else
            {
                entries.push_back(fn);
            }
        }

        AppendInterfaceFieldOffsetSlots(structName, ifaceName, pd.StructType, pd.ConfigFields, entries);

        // Trailing slot: full concrete destructor (or null) for delete-through-interface.
        // Layout is [typedesc, method0..N-1, fieldOff0..M-1, fullDtor].
        if (auto* dtor = GetOrCreateFullDestructor(structName))
            entries.push_back(llvm::ConstantExpr::getBitCast(dtor, ptrTy));
        else
            entries.push_back(llvm::ConstantPointerNull::get(ptrTy));

        auto arrTy = llvm::ArrayType::get(ptrTy, entries.size());
        auto vtableConst = llvm::ConstantArray::get(arrTy, entries);
        auto vtableGlobal = new llvm::GlobalVariable(
            *module, arrTy, true,
            llvm::GlobalValue::InternalLinkage,
            vtableConst, structName + "_" + ifaceName + "_vtable");

        pd.VTables[ifaceName] = vtableGlobal;
        return vtableGlobal;
    }

llvm::GlobalVariable* LLVMBackend::GetOrCreateVTable(const std::string& structName, const std::string& ifaceName)
{
        // Programs have their own VTable cache separate from dataStructures.
        auto progIt = programTable.find(structName);
        if (progIt != programTable.end())
            return GetOrCreateProgramVTable(progIt->second, structName, ifaceName);

        auto& sd = dataStructures[structName];
        auto it = sd.VTables.find(ifaceName);
        if (it != sd.VTables.end()) return it->second;

        if (const auto* methods = FindInterface(ifaceName))
            for (const auto& method : *methods)
                if (auto* impl = LookupInterfaceMethodImpl(structName, method))
                    RecordAliasReturnAddressUse(impl, ifaceName);

        const auto* ifaceMethods = FindInterface(ifaceName);
        if (ifaceMethods == nullptr)
        {
            LogErrorMessage("GetOrCreateVTable: unknown interface '{}'",
                { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }) });
            return nullptr;
        }

        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        std::vector<llvm::Constant*> entries;

        // First entry: pointer to unique per-struct type descriptor global (for 'is'/'as' checks)
        // Lazily create the descriptor here if CreateStructType wasn't called first.
        if (sd.typeDescriptor == nullptr)
        {
            sd.typeDescriptor = new llvm::GlobalVariable(
                *module, builder->getInt8Ty(), true,
                llvm::GlobalValue::InternalLinkage,
                builder->getInt8(0), structName + "_typedesc");
        }
        entries.push_back(sd.typeDescriptor);

        for (const auto& method : *ifaceMethods)
        {
            llvm::Function* fn = LookupInterfaceMethodImpl(structName, method);
            if (fn == nullptr)
            {
                if (const FunctionSymbol* mismatch = FindInterfaceReturnMismatch(structName, method))
                {
                    ReportInterfaceReturnMismatch(structName, ifaceName, method, *mismatch);
                    entries.push_back(llvm::ConstantPointerNull::get(ptrTy));
                    continue;
                }
                LogErrorMessage("GetOrCreateVTable: '{}' does not implement '{}::{}'",
                                { SpellType(*this, TypeAndValue{ .TypeName = structName }),
                                  SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), method.Name });
                entries.push_back(llvm::ConstantPointerNull::get(ptrTy));
            }
            else
            {
                entries.push_back(fn);
            }
        }

        AppendInterfaceFieldOffsetSlots(structName, ifaceName, sd.StructType, sd.StructFields, entries);

        // Trailing slot: full concrete destructor (or null) for delete-through-interface.
        // Layout is [typedesc, method0..N-1, fieldOff0..M-1, fullDtor].
        if (auto* dtor = GetOrCreateFullDestructor(structName))
            entries.push_back(llvm::ConstantExpr::getBitCast(dtor, ptrTy));
        else
            entries.push_back(llvm::ConstantPointerNull::get(ptrTy));

        auto arrTy = llvm::ArrayType::get(ptrTy, entries.size());
        auto vtableConst = llvm::ConstantArray::get(arrTy, entries);
        auto vtableGlobal = new llvm::GlobalVariable(
            *module,
            arrTy,
            true,
            llvm::GlobalValue::InternalLinkage,
            vtableConst,
            structName + "_" + ifaceName + "_vtable"
        );

        sd.VTables[ifaceName] = vtableGlobal;
        return vtableGlobal;
    }

llvm::Value* LLVMBackend::BuildInterfaceFatValue(llvm::Value* vtable, llvm::Value* dataPtr)
{
        auto fatTy = GetFatPtrType();
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        llvm::Value* v = llvm::UndefValue::get(fatTy);
        v = builder->CreateInsertValue(v, builder->CreateBitCast(vtable, ptrTy), { 0u });
        v = builder->CreateInsertValue(v, builder->CreateBitCast(dataPtr, ptrTy), { 1u });
        return v;
    }

llvm::Value* LLVMBackend::CoerceArgToInterface(const NamedVariable& arg, llvm::Value* val,
                                      const std::string& ifaceName, const std::string& calleeDesc)
{
        if (val == nullptr || ifaceName.empty()) return val;
        // Same hole as ReboxInterfaceIfNeeded: an unrouted name as the PARAMETER type would skip
        // boxing entirely and drop a raw struct into a fat-pointer slot.
        RecordInterfaceMaterialization(ifaceName, "an argument type");
        if (!IsInterfaceType(ifaceName)) return val;
        if (arg.TypeAndValue.IsInterface)
            return ReboxInterfaceIfNeeded(val, arg.TypeAndValue.TypeName, ifaceName);
        if (val->getType() == GetFatPtrType()) return val;   // already a fat pointer
        // A written nullptr is the empty interface value.
        if (llvm::isa<llvm::ConstantPointerNull>(val) && arg.TypeAndValue.TypeName.empty())
            return NullInterfaceValue();

        std::string structName = arg.TypeAndValue.TypeName;
        if (structName.empty() && arg.BaseType)
            if (auto* st = llvm::dyn_cast<llvm::StructType>(arg.BaseType))
                structName = st->getName().str();

        if (structName.empty() || !StructImplementsInterface(structName, ifaceName))
        {
            LogErrorMessage(
                "cannot pass '{}' as interface parameter '{}' of {} - it does not implement '{}'",
                { structName.empty() ? "<unknown>" : SpellType(*this,
                      TypeAndValue{ .TypeName = structName }),
                  SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), calleeDesc,
                  SpellType(*this, TypeAndValue{ .TypeName = ifaceName }) });
            return val;
        }

        auto* vtable = GetOrCreateVTable(structName, ifaceName);
        llvm::Value* dataPtr = nullptr;
        if (arg.TypeAndValue.Pointer)
            dataPtr = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
        else if (arg.Storage != nullptr)
            dataPtr = arg.Storage;
        else
        {
            auto* structTy = arg.BaseType ? arg.BaseType : GetType(arg.TypeAndValue);
            if (structTy == nullptr || structTy->isVoidTy() || arg.Primary == nullptr)
            {
                LogErrorMessage(
                    "argument for interface parameter '{}' of {} has no resolved storage",
                    { SpellType(*this, TypeAndValue{ .TypeName = ifaceName }), calleeDesc });
                return val;
            }
            auto* tempAlloca = AllocaAtEntry(structTy, nullptr);
            builder->CreateStore(arg.Primary, tempAlloca);
            dataPtr = tempAlloca;
        }
        return BuildInterfaceFatValue(vtable, dataPtr);
    }

void LLVMBackend::RecordScannedStructInterfaces(const std::string& structName, std::vector<std::string> ifaceNames)
{
        if (structName.empty() || ifaceNames.empty()) return;
        scannedInterfaceImpls[structName] = std::move(ifaceNames);
    }

void LLVMBackend::RecordUncertainInterfaceImpl(const std::string& ifaceName)
{
        if (ifaceName.empty()) return;
        uncertainInterfaceImpls.insert(ifaceName);
        uncertainOtherInterfaceImpls_.insert(ifaceName);
    }

void LLVMBackend::RecordUncertainGenericClassInterfaceImpl(const std::string& ifaceName)
{
        if (ifaceName.empty()) return;
        uncertainInterfaceImpls.insert(ifaceName);
        uncertainGenericClassInterfaceImpls_.insert(ifaceName);
    }

void LLVMBackend::RecordCertainInstantiatedInterface(const std::string& mangledName)
{
        if (!mangledName.empty()) certainInstantiatedInterfaces_.insert(mangledName);
    }

void LLVMBackend::RecordIfConstGuardedInterfaceImpl(const std::string& className,
                                           std::vector<std::string> guardChain, const void* node,
                                           std::vector<std::vector<std::string>> ifaceCandidates)
{
        if (className.empty() || ifaceCandidates.empty()) return;
        ifConstGuardedImpls_.push_back(IfConstGuardedImpl{
            className, std::move(guardChain), node, std::move(ifaceCandidates) });
    }

void LLVMBackend::RetractIfConstGuardedInterfaceImpl(const void* node)
{
        if (node == nullptr) return;
        std::erase_if(ifConstGuardedImpls_,
                      [node](const IfConstGuardedImpl& g) { return g.Node == node; });
    }

void LLVMBackend::PeelIfConstGuardedInterfaceImpl(const void* node)
{
        if (node == nullptr) return;
        for (auto& g : ifConstGuardedImpls_)
            if (g.Node == node && !g.GuardChain.empty())
                g.GuardChain.erase(g.GuardChain.begin());
    }

std::string LLVMBackend::ResolveGuardedBaseCandidate(const std::vector<std::string>& candidates) const
{
        for (const auto& raw : candidates)
        {
            std::string resolved = ResolveTypeAlias(raw);
            if (HasInterface(resolved)) return ResolveInterfaceName(resolved);
        }
        return {};
    }

bool LLVMBackend::FindIfConstGuardedImplementor(const std::string& ifaceName, std::string& classOut,
                                       std::vector<std::string>& guardChainOut,
                                       size_t& countOut) const
{
        std::string want = ResolveTypeAlias(ifaceName);
        std::unordered_set<std::string> seen;
        countOut = 0;
        for (const auto& guarded : ifConstGuardedImpls_)
        {
            bool provides = false;
            for (const auto& candidates : guarded.InterfaceCandidates)
            {
                // Blame rests on a FACT, so only the resolved name may be tested. A surplus
                // candidate here would fabricate an implements-claim the class never made.
                std::string declared = ResolveGuardedBaseCandidate(candidates);
                if (declared.empty()) continue;
                if (declared == want || InterfaceInheritsFrom(declared, want)) { provides = true; break; }
            }
            if (!provides) continue;
            if (!seen.insert(guarded.ClassName).second) continue;
            if (countOut == 0) { classOut = guarded.ClassName; guardChainOut = guarded.GuardChain; }
            countOut++;
        }
        return countOut > 0;
    }

bool LLVMBackend::InterfaceImplementorSetIsUncertain(const std::string& ifaceName) const
{
        if (importCompileDepth_ > 0) return true;
        if (uncertainInterfaceImpls.count(ifaceName) > 0) return true;
        // A monomorphized name inherits its template's uncertainty. The INSTANCE is the exception:
        // every implementor registers under the mangled name, so once instantiation is drained
        // the instance has a closed world of its own even though the template never can. A call
        // spelled on the bare TEMPLATE name inside generic code is not an instance and stays
        // uncertain, which is what keeps the accepting polarity where it belongs.
        std::string_view base = MangledBase(ifaceName);
        if (base != ifaceName)
        {
            if (interfaceInstancesSettled_ && certainInstantiatedInterfaces_.count(ifaceName) > 0)
                return false;
            return uncertainInterfaceImpls.count(std::string(base)) > 0;
        }
        return false;
    }

bool LLVMBackend::TypeMayProvideInterface(const std::string& typeName, const std::string& ifaceName) const
{
        if (StructImplementsInterface(typeName, ifaceName)) return true;
        auto it = scannedInterfaceImpls.find(typeName);
        if (it == scannedInterfaceImpls.end()) return false;
        // Exact names only - no trailing-component heuristic. A base clause is a bare Identifier in
        // the grammar and a namespaced interface still registers unqualified, so both sides are
        // already bare; a `using` alias is resolved, which the scanner could not do yet.
        std::string want = ResolveTypeAlias(ifaceName);
        for (const auto& declaredRaw : it->second)
        {
            std::string declared = ResolveTypeAlias(declaredRaw);
            if (declared == want || InterfaceInheritsFrom(declared, want)) return true;
        }
        return false;
    }

bool LLVMBackend::AnyTypeMayProvideInterface(const std::string& ifaceName) const
{
        // A struct naming no interface can still provide one through a program or a scanned base
        // clause; the two loops after this one visit exactly those names.
        for (const auto& [name, sd] : dataStructures)
            if (!sd.Interfaces.empty() && TypeMayProvideInterface(name, ifaceName)) return true;
        for (const auto& [name, pd] : programTable)
            if (TypeMayProvideInterface(name, ifaceName)) return true;
        for (const auto& [name, ifaces] : scannedInterfaceImpls)
            if (TypeMayProvideInterface(name, ifaceName)) return true;
        return false;
    }

/*
 * The CLOSED WORLD of an interface: every registered type that may provide it. False means the
 * set cannot be trusted (still inside an import, or an uncertain template), which every caller
 * must read as "no proof" - the unknown-accepts polarity the ownership guards are built on.
 */
bool LLVMBackend::EnumerateInterfaceImplementors(const std::string& ifaceNameIn,
                                                 std::vector<std::string>& out,
                                                 bool allowKnownGenericClassInstances) const
{
        std::string ifaceName = ResolveTypeAlias(ifaceNameIn);
        if (ifaceName.empty() || !IsInterfaceType(ifaceName)) return false;
        if (InterfaceImplementorSetIsUncertain(ifaceName))
        {
            // An instance inherits its template's uncertainty, so test the name that carries it
            // (a core generic class base clause marks only the template when core is parsed).
            std::string uncertainName = ifaceName;
            if (uncertainInterfaceImpls.count(uncertainName) == 0)
                uncertainName = std::string(MangledBase(ifaceName));
            bool onlyGenericClassUncertainty = allowKnownGenericClassInstances
                && importCompileDepth_ == 0
                && uncertainInterfaceImpls.count(uncertainName) > 0
                && uncertainGenericClassInterfaceImpls_.count(uncertainName) > 0
                && uncertainOtherInterfaceImpls_.count(uncertainName) == 0;
            if (!onlyGenericClassUncertainty) return false;
        }
        std::unordered_set<std::string> seen;
        auto consider = [&](const std::string& name)
        {
            if (!TypeMayProvideInterface(name, ifaceName)) return;
            if (seen.insert(name).second) out.push_back(name);
        };
        for (const auto& [name, sd] : dataStructures)
            if (!sd.Interfaces.empty()) consider(name);  // the other names: the two loops below
        for (const auto& [name, pd] : programTable)              consider(name);
        for (const auto& [name, ifaces] : scannedInterfaceImpls) consider(name);
        // Deterministic order: the diagnostic below names implementors, and a map walk is not.
        std::sort(out.begin(), out.end());
        return !out.empty();
    }

bool LLVMBackend::InterfaceConversionIsProvablyImpossible(const std::string& srcIfaceIn,
                                                 const std::string& dstIfaceIn) const
{
        std::string srcIface = ResolveTypeAlias(srcIfaceIn);
        std::string dstIface = ResolveTypeAlias(dstIfaceIn);
        if (srcIface.empty() || dstIface.empty() || srcIface == dstIface) return false;
        if (!IsInterfaceType(srcIface) || !IsInterfaceType(dstIface)) return false;
        if (InterfaceInheritsFrom(srcIface, dstIface) || InterfaceInheritsFrom(dstIface, srcIface))
            return false;
        if (InterfaceImplementorSetIsUncertain(srcIface) || InterfaceImplementorSetIsUncertain(dstIface))
            return false;

        bool sawSourceImplementor = false;
        auto consider = [&](const std::string& name) -> bool
        {
            if (!TypeMayProvideInterface(name, srcIface)) return true;
            sawSourceImplementor = true;
            return !TypeMayProvideInterface(name, dstIface);
        };
        for (const auto& [name, sd] : dataStructures)
            if (!sd.Interfaces.empty() && !consider(name)) return false;  // others: loops below
        for (const auto& [name, pd] : programTable)           if (!consider(name)) return false;
        for (const auto& [name, ifaces] : scannedInterfaceImpls) if (!consider(name)) return false;
        // No implementor at all means the registry cannot answer the question - stay silent.
        return sawSourceImplementor;
    }

void LLVMBackend::RecordInterfaceMaterialization(const std::string& nameIn, const std::string& role)
{
        // Cheapest possible early-out first: no routed instance anywhere means nothing to record,
        // and this runs on every local / global / field / parameter / argument.
        if (gts.genericInterfaceInstances.empty() || nameIn.empty()) return;
        std::string name = ResolveTypeAlias(nameIn);
        // Only a name the routing actually treats as a fat pointer can be the bug state.
        if (name.empty() || gts.genericInterfaceInstances.count(name) == 0) return;
        gts.materializedInterfaceUses.push_back(
            { name, sourceFileName, currentLine, currentColumn, role });
    }

void LLVMBackend::ResolveMaterializedInterfaceUses()
{
        if (gts.materializedInterfaceUses.empty()) return;
        auto uses = std::move(gts.materializedInterfaceUses);
        gts.materializedInterfaceUses.clear();
        // Deterministic order. NOTE: this is file/line/column of the RECORDING site, which for a
        // struct field is the field's declaration - so several fields of one template share a line
        // and the order among them is the order they were laid out, not textual "source order".
        std::stable_sort(uses.begin(), uses.end(),
            [](const GenericTemplateState::MaterializedInterfaceUse& a,
               const GenericTemplateState::MaterializedInterfaceUse& b)
            {
                if (a.File != b.File) return a.File < b.File;
                if (a.Line != b.Line) return a.Line < b.Line;
                return a.Column < b.Column;
            });

        std::vector<const GenericTemplateState::MaterializedInterfaceUse*> offenders;
        std::unordered_set<std::string> seen;
        bool anyIfConst = false;
        for (const auto& u : uses)
        {
            if (HasInterface(u.MangledName)) continue;
            std::string key = u.MangledName + "\x1f" + u.Role + "\x1f" + u.File
                            + "\x1f" + std::to_string(u.Line) + ":" + std::to_string(u.Column);
            if (!seen.insert(key).second) continue;
            offenders.push_back(&u);
            if (gts.ifConstUncertainInterfaceNames.count(TemplateBaseOfMangledName(u.MangledName)))
                anyIfConst = true;
        }
        if (offenders.empty()) return;

        // Name every offender in the body; the caret goes on the first one.
        const auto& first = *offenders.front();
        std::string body = std::format(
            "generic interface '{}' was never instantiated, so it has no method table and cannot "
            "carry a value - it is used here as {}.", first.MangledName, first.Role);
        for (size_t i = 1; i < offenders.size(); i++)
        {
            const auto& u = *offenders[i];
            body += std::format("\n  also: '{}' as {} at {}({},{})",
                                u.MangledName, u.Role, u.File, u.Line, u.Column);
        }
        if (anyIfConst)
            body += "\n  One or more of these interfaces is declared inside an 'if const' whose "
                    "condition this pass could not evaluate; if that branch is not taken for this "
                    "target, move the declaration outside the 'if const' or guard the uses with the "
                    "same condition.";

        // Point the caret at the first offender. LogError does not return (exit(1) or throw), so
        // this location is never restored - nothing runs after it.
        sourceFileName = first.File;
        currentLine = first.Line;
        currentColumn = first.Column;
        LogRawError(body);
    }

std::string LLVMBackend::TemplateBaseOfMangledName(const std::string& mangled)
{
        return std::string(MangledBase(mangled));
    }

llvm::Value* LLVMBackend::ReboxInterfaceIfNeeded(llvm::Value* fatVal, const std::string& srcIface,
                                        const std::string& dstIface)
{
        if (fatVal == nullptr || fatVal->getType() != GetFatPtrType() || dstIface.empty()) return fatVal;
        if (srcIface == kAmbiguousFatInterface) return RebuildInterfaceFatValue(fatVal, dstIface);
        if (srcIface.empty() || srcIface == dstIface) return fatVal;
        // Recorded before the IsInterfaceType early-out below silently passes the value through
        // unconverted: an unrouted name on either side is the vtable-laundering state.
        RecordInterfaceMaterialization(srcIface, "the source of an interface conversion");
        RecordInterfaceMaterialization(dstIface, "the target of an interface conversion");
        if (!IsInterfaceType(srcIface) || !IsInterfaceType(dstIface)) return fatVal;
        // A rebuild with no possible typedesc match would silently yield a null vtable that the
        // next method call dispatches through. Reject it here, where both names are still known.
        if (InterfaceConversionIsProvablyImpossible(srcIface, dstIface))
        {
            LogErrorMessage(
                "cannot convert interface '{}' to interface '{}' - no class implementing '{}' "
                "implements '{}'", { srcIface, dstIface, srcIface, dstIface });
            return fatVal;
        }
        return RebuildInterfaceFatValue(fatVal, dstIface);
    }

llvm::Value* LLVMBackend::RebuildInterfaceFatValue(llvm::Value* fatVal, const std::string& dstIface)
{
        llvm::Function* thunk = GetOrCreateInterfaceReboxThunk(dstIface);
        return builder->CreateCall(thunk->getFunctionType(), thunk, { fatVal }, "up_rebox");
    }

llvm::Value* LLVMBackend::TypeDescImplementsInterface(llvm::Value* typeDesc, const std::string& ifaceName)
{
        auto* fnTy = llvm::FunctionType::get(builder->getInt1Ty(),
            { cflat_llvm::PointerTo(builder->getInt8Ty()) }, false);
        auto* thunk = GetOrCreateDeferredInterfaceThunk(InterfaceThunk::Test, ifaceName, fnTy, nullptr);
        return builder->CreateCall(fnTy, thunk, { typeDesc }, "is_iface");
    }

llvm::Value* LLVMBackend::InterfaceVTableOfTypeDesc(llvm::Value* typeDesc, const std::string& ifaceName)
{
        auto* ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());
        auto* fnTy = llvm::FunctionType::get(ptrTy, { ptrTy }, false);
        auto* thunk = GetOrCreateDeferredInterfaceThunk(InterfaceThunk::VTable, ifaceName, fnTy, nullptr);
        return builder->CreateCall(fnTy, thunk, { typeDesc }, "as_vtable");
    }

llvm::Function* LLVMBackend::GetOrCreateInterfaceReboxThunk(const std::string& dstIface)
{
        // Capture the site's context now: at finalization importCompileDepth_ is 0 and the
        // scanner's uncertainty registry no longer describes what was knowable here.
        InterfaceReboxSite site{ sourceFileName, currentLine, currentColumn,
                                 importCompileDepth_ > 0,
                                 InterfaceImplementorSetIsUncertain(dstIface) };
        auto* fatTy = GetFatPtrType();
        return GetOrCreateDeferredInterfaceThunk(InterfaceThunk::Rebox, dstIface,
            llvm::FunctionType::get(fatTy, { fatTy }, false), &site);
    }

llvm::Function* LLVMBackend::GetOrCreateDeferredInterfaceThunk(InterfaceThunk kind,
    const std::string& iface, llvm::FunctionType* fnTy, const InterfaceReboxSite* site)
{
        const std::string name = std::string(InterfaceThunkPrefix(kind)) + iface;
        if (auto it = deferredIfaceReboxIndex_.find(name); it != deferredIfaceReboxIndex_.end())
        {
            auto& known = deferredIfaceRebox_[it->second];
            if (site != nullptr) known.Sites.push_back(*site);
            return known.Thunk;
        }
        auto* fn = llvm::Function::Create(fnTy, llvm::Function::InternalLinkage, name, *module);
        fn->arg_begin()->setName("src");
        deferredIfaceReboxIndex_[name] = deferredIfaceRebox_.size();
        DeferredInterfaceRebox thunk{ iface, fn, {}, kind };
        if (site != nullptr) thunk.Sites.push_back(*site);
        deferredIfaceRebox_.push_back(std::move(thunk));
        // Backstop: a bodyless internal function fails the verifier, so a late thunk is filled
        // in on the spot. It fires MID-BODY, so it needs the full builder bracket.
        if (deferredIfaceReboxDrained_)
        {
            FullBuilderStateScope outer(this);
            InterfaceReboxEmitScope park(this);
            EmitInterfaceReboxBody(deferredIfaceRebox_.back());
        }
        return fn;
    }

void LLVMBackend::AdoptInterfaceReboxThunksFromModule()
{
        for (llvm::Function& fn : module->functions())
        {
            if (!fn.empty() || fn.isMaterializable()) continue;
            const std::string name = fn.getName().str();
            const auto kind = name.starts_with(kInterfaceTestPrefix) ? InterfaceThunk::Test
                : name.starts_with(kInterfaceVTablePrefix) ? InterfaceThunk::VTable : InterfaceThunk::Rebox;
            if (!name.starts_with(InterfaceThunkPrefix(kind))) continue;
            if (deferredIfaceReboxIndex_.count(name) > 0) continue;
            // The real site is in the core library this cache was built from, and is long gone.
            // Record it as an import site so the diagnostic never reports an empty location.
            InterfaceReboxSite site{ std::string(kCoreBitcodeCacheOrigin), 0, 0, true, true };
            deferredIfaceReboxIndex_[name] = deferredIfaceRebox_.size();
            deferredIfaceRebox_.push_back(DeferredInterfaceRebox{
                name.substr(InterfaceThunkPrefix(kind).size()), &fn, { std::move(site) }, kind });
        }
    }

std::vector<std::pair<std::string, llvm::GlobalVariable*>> LLVMBackend::InterfaceImplementors(
    const std::string& ifaceName) const
{
        std::vector<std::pair<std::string, llvm::GlobalVariable*>> impls;
        for (auto& [sName, sd] : dataStructures)
            if (sd.typeDescriptor && StructImplementsInterface(sName, ifaceName))
                impls.emplace_back(sName, sd.typeDescriptor);
        for (auto& [pName, pd] : programTable)
            if (pd.typeDescriptor && StructImplementsInterface(pName, ifaceName))
                impls.emplace_back(pName, pd.typeDescriptor);
        return impls;
    }

void LLVMBackend::EmitDeferredInterfaceReboxBodies()
{
        // Set BEFORE the early return: from here on any new thunk must be filled in eagerly.
        deferredIfaceReboxDrained_ = true;
        if (deferredIfaceRebox_.empty()) return;
        // The bodies drive the member builder (CreateBasicBlock/SwitchToBlock/AllocaAtEntry all
        // key off it), so park the walk's insert point, function and debug scope around them.
        InterfaceReboxEmitScope park(this);
        // Index-based and re-reading size(): a nested get-or-create may append while this runs,
        // and draining to a fixed point is required - a bodyless internal function fails verify.
        for (size_t i = 0; i < deferredIfaceRebox_.size(); i++)
            EmitInterfaceReboxBody(deferredIfaceRebox_[i]);
    }

void LLVMBackend::EmitTypeDescLookupBody(const DeferredInterfaceRebox& site)
{
        currentFunction = site.Thunk;
        SwitchToBlock(llvm::BasicBlock::Create(*context, "entry", site.Thunk));
        llvm::Value* result = llvm::Constant::getNullValue(site.Thunk->getReturnType());
        for (const auto& [implName, typeDesc] : InterfaceImplementors(site.DstInterface))
        {
            llvm::Value* answer = builder->getInt1(true);
            if (site.Kind == InterfaceThunk::VTable) answer = GetOrCreateVTable(implName, site.DstInterface);
            result = builder->CreateSelect(
                builder->CreateICmpEQ(&*site.Thunk->arg_begin(), typeDesc), answer, result);
        }
        builder->CreateRet(result);
    }

void LLVMBackend::EmitInterfaceReboxBody(DeferredInterfaceRebox site)
{
        llvm::Function* fn = site.Thunk;
        if (!fn->empty() || fn->isMaterializable()) return;
        if (site.Kind != InterfaceThunk::Rebox)
        {
            EmitTypeDescLookupBody(site);
            return;
        }
        const std::string& dstIface = site.DstInterface;

        auto fatTy = GetFatPtrType();
        auto ptrTy = cflat_llvm::PointerTo(builder->getInt8Ty());

        currentFunction = fn;
        SwitchToBlock(llvm::BasicBlock::Create(*context, "entry", fn));

        llvm::Value* src = &*fn->arg_begin();
        llvm::Value* dataPtr   = builder->CreateExtractValue(src, { 1u }, "up_data");
        llvm::Value* vtablePtr = builder->CreateExtractValue(src, { 0u }, "up_vtable");

        auto* resultAlloca = CreateAlloca(fatTy);
        builder->CreateStore(llvm::ConstantAggregateZero::get(fatTy), resultAlloca);
        auto* afterBlock = CreateBasicBlock("upcast_after");

        // A null (failed-cast) source has no vtable to read a typedesc from: stay zeroed.
        auto* liveBlock = CreateBasicBlock("upcast_live");
        builder->CreateCondBr(
            builder->CreateICmpEQ(vtablePtr, llvm::ConstantPointerNull::get(ptrTy)), afterBlock, liveBlock);
        SwitchToBlock(liveBlock);

        llvm::Value* loadedDesc = builder->CreateLoad(ptrTy,
            builder->CreateGEP(ptrTy, vtablePtr, builder->getInt32(0)), "up_typedesc");

        auto emitCase = [&](const std::string& implName, llvm::GlobalVariable* typeDesc)
        {
            auto* matchBlock = CreateBasicBlock("upcast_match");
            auto* nextBlock  = CreateBasicBlock("upcast_next");
            builder->CreateCondBr(builder->CreateICmpEQ(loadedDesc, typeDesc), matchBlock, nextBlock);
            SwitchToBlock(matchBlock);
            builder->CreateStore(BuildInterfaceFatValue(GetOrCreateVTable(implName, dstIface), dataPtr), resultAlloca);
            builder->CreateBr(afterBlock);
            SwitchToBlock(nextBlock);
        };

        // Snapshot the implementor names first: GetOrCreateVTable inside emitCase can register
        // further types and invalidate an iterator over dataStructures / programTable.
        const auto impls = InterfaceImplementors(dstIface);
        for (const auto& [implName, typeDesc] : impls)
            emitCase(implName, typeDesc);

        builder->CreateBr(afterBlock);
        SwitchToBlock(afterBlock);
        builder->CreateRet(builder->CreateLoad(fatTy, resultAlloca));

        ReportInterfaceReboxHasNoImplementor(site, impls.empty());
    }

void LLVMBackend::ReportInterfaceReboxHasNoImplementor(const DeferredInterfaceRebox& site, bool noCases)
{
        if (!noCases) return;
        const InterfaceReboxSite* reportAt = nullptr;
        for (const auto& s : site.Sites)
        {
            // A site inside an import is never blamed: it is dead code in a library the user
            // does not own, and the location would point into a file they cannot edit.
            if (s.InImport) continue;
            // A site that could not settle the implementor set - a generic implementor that was
            // never monomorphized, an `if const` base clause - proves nothing.
            if (s.Uncertain) return;
            if (reportAt == nullptr) reportAt = &s;
        }
        // Every site was inside an import (or the thunk was adopted from the bitcode cache):
        // stay silent, matching the importCompileDepth_ suppression this check used to have.
        if (reportAt == nullptr) return;
        // The scanner registry may still know a type that supplies the interface even though
        // nothing was monomorphized from it.
        if (AnyTypeMayProvideInterface(site.DstInterface)) return;

        // Caller parks these (InterfaceReboxEmitScope); LogError has no parse context here.
        sourceFileName = reportAt->File;
        currentLine = reportAt->Line;
        currentColumn = reportAt->Column;

        // Same rejection either way - only the wording differs. A class guarded by an `if const`
        // arm this build did not take is absent for a reason the user can act on, so name it.
        std::string guardedClass;
        std::vector<std::string> guardChain;
        size_t guardedCount = 0;
        if (FindIfConstGuardedImplementor(site.DstInterface, guardedClass, guardChain, guardedCount))
        {
            // Chain[0] is the arm this build did not take; the rest is where the class sits INSIDE
            // it - stated as position, never as another takenness claim, since those are unknown.
            std::string guard = guardChain.empty() ? "an 'if const' branch" : guardChain.front();
            std::string nest;
            for (size_t i = 1; i < guardChain.size(); i++)
                nest += (i == 1 ? "" : ", then ") + guardChain[i];
            guard = TruncateDiagnosticText(guard, kIfConstConditionTextLimit);
            nest = TruncateDiagnosticText(nest, kIfConstConditionTextLimit);
            if (guardedCount == 1)
            {
                if (nest.empty())
                    LogErrorMessage(
                        "cannot convert to interface '{}' - the only class implementing it, '{}', is "
                        "declared inside {} that is not taken in this build",
                        { SpellType(*this, TypeAndValue{ .TypeName = site.DstInterface }),
                          SpellType(*this, TypeAndValue{ .TypeName = guardedClass }), guard });
                else
                    LogErrorMessage(
                        "cannot convert to interface '{}' - the only class implementing it, '{}', is "
                        "declared inside {} that is not taken in this build, further nested inside {}",
                        { SpellType(*this, TypeAndValue{ .TypeName = site.DstInterface }),
                          SpellType(*this, TypeAndValue{ .TypeName = guardedClass }), guard, nest });
            }
            else
            {
                if (nest.empty())
                    LogErrorMessage(
                        "cannot convert to interface '{}' - all {} classes implementing it are declared "
                        "inside 'if const' arms that are not taken in this build (for example '{}', "
                        "declared inside {})",
                        { SpellType(*this, TypeAndValue{ .TypeName = site.DstInterface }),
                          std::to_string(guardedCount),
                          SpellType(*this, TypeAndValue{ .TypeName = guardedClass }), guard });
                else
                    LogErrorMessage(
                        "cannot convert to interface '{}' - all {} classes implementing it are declared "
                        "inside 'if const' arms that are not taken in this build (for example '{}', "
                        "declared inside {}, further nested inside {})",
                        { SpellType(*this, TypeAndValue{ .TypeName = site.DstInterface }),
                          std::to_string(guardedCount),
                          SpellType(*this, TypeAndValue{ .TypeName = guardedClass }), guard, nest });
            }
            return;
        }
        LogErrorMessage(
            "cannot convert to interface '{}' - no class implements it",
            { SpellType(*this, TypeAndValue{ .TypeName = site.DstInterface }) });
    }
