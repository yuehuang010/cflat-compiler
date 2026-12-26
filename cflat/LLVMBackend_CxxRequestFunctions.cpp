#pragma warning(push)
#pragma warning(disable: 4244 4267)
#include <bit>
#include <llvm/ADT/ScopeExit.h>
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
#include <llvm/Transforms/Utils/ModuleUtils.h>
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

bool LLVMBackend::RequestGeneratedCxxWrapper(const CxxRequestGroup& group,
                                             const std::string& requestedSource,
                                             const std::string& wrapperName,
                                             const std::string& cacheTag,
                                             CSigEntry& signature,
                                             std::string& error,
                                             bool persistOnSuccess,
                                             bool allowIncremental)
{
        // A non-trivial class into a C `...` is clang's default error that -Wno-everything silences
        // to a run-time trap; the wrapper keeps it an error, as a plain C++ call has it. The pragma
        // follows the request's own `#include` lines and every preamble stays an unchanged prefix.
        std::string guardedSource = requestedSource;
        {
            size_t bodyAt = 0;
            while (guardedSource.compare(bodyAt, 8, "#include") == 0)
            {
                const size_t end = guardedSource.find('\n', bodyAt);
                if (end == std::string::npos) break;
                bodyAt = end + 1;
            }
            guardedSource.insert(bodyAt,
                "#pragma clang diagnostic push\n#pragma clang diagnostic error \"-Wnon-pod-varargs\"\n");
            guardedSource += "\n#pragma clang diagnostic pop\n";
        }
        // A wrapper that hands a CFlat closure to C++ names __cflat_closure<>: define it first.
        std::string withClosurePreamble;
        if (requestedSource.find("__cflat_closure<") != std::string::npos)
        {
            withClosurePreamble = CxxClosureWrapperPreamble();
            if (requestedSource.find("__cflat_string_arg") != std::string::npos
                || requestedSource.find("__cflat_move_string_arg") != std::string::npos)
                withClosurePreamble += CxxClosureStringWrapperPreamble();
            // Declare the closure ABI entries the wrapper's closure types name (redeclarable).
            std::set<std::string> entries;
            const std::string prefix = "__cflat_closure_abi_";
            for (size_t at = requestedSource.find(prefix); at != std::string::npos;
                 at = requestedSource.find(prefix, at + 1))
            {
                size_t end = at + prefix.size();
                while (end < requestedSource.size()
                       && (std::isalnum((unsigned char)requestedSource[end]) || requestedSource[end] == '_'))
                    ++end;
                entries.insert(requestedSource.substr(at, end - at));
            }
            for (const std::string& entry : entries)
                withClosurePreamble += "extern \"C\" void " + entry + "();\n";
            withClosurePreamble += guardedSource;
        }
        // NOINC2: a one-shot TU holds no earlier chunk, so it carries the [cpp] structs it names.
        std::string fallbackSource;
        if (!(UseCxxIncrementalRequests() && allowIncremental))
        {
            const std::string& named = withClosurePreamble.empty() ? guardedSource
                                                                   : withClosurePreamble;
            if (std::string missing = MissingGeneratedCxxRecordDefinitions(named); !missing.empty())
                fallbackSource = std::move(missing) + named;
        }
        const std::string& wrapperSource = !fallbackSource.empty() ? fallbackSource
            : withClosurePreamble.empty() ? guardedSource : withClosurePreamble;
        const bool emitDefinitions = symbolSink_ == nullptr;
        const std::string negativeSource = BuildCxxRequestPrologue(group, {}, false) + wrapperSource;
        const std::vector<std::string> negativeArgs = BuildCxxRequestClangArgs(group);
        // Once this compile holds failures, a refusal can read differently (an earlier failure drops
        // an overload): the key names the whole failure set, so only the same context reuses it.
        const std::string priorFailures = CxxFailedInstantiationsDigest();
        // An owner probe refused in this TU earlier (a failed chunk) can change this refusal.
        const std::string failureGroupsContentKey = CxxFailureGroupsContentKey()
            + CxxRequestGroupsContentKey(group, "RG", {}) + CxxRejectedOwnerProbesKey(group);
        auto negativeKeyFor = [&](bool withDefinitions, const std::string& suffix) {
            return CxxTypeRequestCacheKey(group, wrapperName, negativeSource, negativeArgs,
                                          withDefinitions)
                + failureGroupsContentKey
                // NEG2 leaves pre-fix text-only refusals unreadable: they carry no location proof.
                // Header cache v361 adds the FailureKeys segment; a v360 entry is never read.
                + "|" + cacheTag + "|NEG2" + suffix;
        };
        const std::string negativeKey = negativeKeyFor(emitDefinitions, priorFailures);
        // Stored as "error 0x1e cause 0x1e FailureKeys (0x1f separated) 0x1e callee symbol".
        auto storedFailureKeys = [](const std::string& stored) {
            std::vector<std::string> keys;
            const size_t keysAt = stored.find('\x1e', stored.find('\x1e') + 1);
            const size_t symbolAt = std::min(stored.find('\x1e', keysAt + 1), stored.size());
            for (size_t at = keysAt + 1; at < symbolAt;)
            {
                size_t end = stored.find('\x1f', at);
                if (end == std::string::npos || end > symbolAt) end = symbolAt;
                if (end > at) keys.push_back(stored.substr(at, end - at));
                at = end + 1;
            }
            return keys;
        };
        auto loadNegative = [&](const std::string& suffix, CFileSigCacheEntry& out) {
            std::string missReason;
            // LSP analysis also answers from a compile's remembered failure (see the positive key).
            const bool loaded = TryLoadCxxTypeRequestCache(group, negativeKeyFor(emitDefinitions, suffix),
                                                           /*emitDefinitions*/ false, out, missReason,
                                                           /*allowDisk*/ true)
                || (!emitDefinitions
                    && TryLoadCxxTypeRequestCache(group, negativeKeyFor(true, suffix),
                                                  /*emitDefinitions*/ false, out, missReason,
                                                  /*allowDisk*/ true));
            return loaded && out.macros.size() == 1
                && out.macros.front().name == kNegativeCxxRequestMarker
                && std::count(out.macros.front().file.begin(), out.macros.front().file.end(),
                              '\x1e') == 3;
        };
        {
            CFileSigCacheEntry negative;
            const bool hit = loadNegative(priorFailures, negative);
            if (hit)
            {
                // error 0x1e clang diagnostic 0x1e FailureKeys (0x1f separated) 0x1e callee symbol.
                const std::string& stored = negative.macros.front().file;
                const size_t split = stored.find('\x1e');
                const size_t keysAt = stored.find('\x1e', split + 1);
                const size_t symbolAt = stored.find('\x1e', keysAt + 1);
                error = stored.substr(0, split);
                lastCxxWrapperNoViableAtRequest_ = negative.macros.front().value == 1;
                lastCxxWrapperCause_ = stored.substr(split + 1, keysAt - split - 1);
                lastCxxWrapperDiagnosticGroups_.clear();
                lastCxxWrapperSelectedSymbol_ = stored.substr(symbolAt + 1);
                std::vector<std::string> keys = storedFailureKeys(stored);
                NoteCxxFailedInstantiations(keys);
                lastCxxWrapperCauseKeys_ = std::move(keys);
                return false;
            }
        }
        lastCxxWrapperCause_.clear();
        pendingCxxWrapperCause_.clear();
        lastCxxWrapperDiagnosticGroups_.clear();
        pendingCxxWrapperDiagnosticGroups_.clear();
        lastCxxWrapperSelectedSymbol_.clear();
        pendingCxxWrapperSelectedSymbol_.clear();
        lastCxxWrapperCauseKeys_.clear();
        pendingCxxWrapperCauseKeys_.clear();
        lastCxxWrapperNoViableAtRequest_ = false;
        pendingCxxWrapperNoViableAtRequest_ = false;
        const unsigned parsesBefore = group.primary < cxxImportGroups_.size()
            ? cxxImportGroups_[group.primary].headerParseCount : 0;
        bool failureInsideWrapper = false;
        bool failureIsBodyRefusal = false;
        auto rememberFailure = [&] {
            CFileSigCacheEntry negative;
            CMacroEntry marker;
            marker.name = kNegativeCxxRequestMarker;
            marker.value = lastCxxWrapperNoViableAtRequest_ ? 1 : 0;
            std::string keys;
            for (const auto& key : lastCxxWrapperCauseKeys_)
                keys += (keys.empty() ? "" : "\x1f") + key;
            marker.file = error + '\x1e' + lastCxxWrapperCause_ + '\x1e' + keys + '\x1e'
                + lastCxxWrapperSelectedSymbol_;
            negative.macros.push_back(std::move(marker));
            StoreCxxTypeRequestCache(group, negativeKey, /*emitDefinitions*/ false,
                                     std::move(negative), /*allowDisk*/ true, nullptr);
        };
        if (RequestGeneratedCxxWrapperUncached(group, wrapperSource, wrapperName, cacheTag,
                                               signature, error, persistOnSuccess,
                                               allowIncremental, &failureInsideWrapper))
        {
            // A callee body an earlier demand check already failed raises no error again here.
            const std::string demand = emitDefinitions ? CheckCxxDemand(wrapperName) : std::string();
            if (demand.empty()) return true;
            lastCxxWrapperCause_ = demand.starts_with("clang: ") ? demand.substr(7) : demand;
            if (auto keys = cxxBodyCheckKeys_.find(wrapperName); keys != cxxBodyCheckKeys_.end())
                lastCxxWrapperCauseKeys_ = keys->second;
            error = lastCxxWrapperCause_;
            // The wrapper's harvest is on disk: remember the refusal too, or a warm compile would
            // reach the verdict without the group and lose the "clang: " form.
            if (const std::string refusal = CxxBodyRefusedWrapperError(group, cacheTag);
                !refusal.empty())
            {
                error = refusal;
                failureIsBodyRefusal = true;
            }
            if (persistOnSuccess && failureIsBodyRefusal) rememberFailure();
            return false;
        }
        lastCxxWrapperCause_ = std::move(pendingCxxWrapperCause_);
        pendingCxxWrapperCause_.clear();
        lastCxxWrapperDiagnosticGroups_ = std::move(pendingCxxWrapperDiagnosticGroups_);
        pendingCxxWrapperDiagnosticGroups_.clear();
        lastCxxWrapperSelectedSymbol_ = std::move(pendingCxxWrapperSelectedSymbol_);
        pendingCxxWrapperSelectedSymbol_.clear();
        lastCxxWrapperCauseKeys_ = std::move(pendingCxxWrapperCauseKeys_);
        pendingCxxWrapperCauseKeys_.clear();
        lastCxxWrapperNoViableAtRequest_ = pendingCxxWrapperNoViableAtRequest_;
        NoteCxxFailedInstantiations(lastCxxWrapperCauseKeys_);
        // The selected constructor's stored refusal is the error, so the remembered failure
        // (and every target's diagnostic wording) replays as the same "clang: ..." text.
        std::vector<std::string> refusalKeys;
        if (const std::string refusal = CxxBodyRefusedWrapperError(group, cacheTag, &refusalKeys);
            !refusal.empty())
        {
            error = refusal;
            lastCxxWrapperCause_ = refusal.substr(7);
            lastCxxWrapperCauseKeys_ = std::move(refusalKeys);
            failureIsBodyRefusal = true;
        }
        // A budget refusal is about this compile, not the wrapper; never remember it.
        const std::optional<unsigned> parseBudget = TuParseBudget();
        const bool budgetRefused = parseBudget.has_value()
            && group.primary < cxxImportGroups_.size()
            && cxxImportGroups_[group.primary].headerParseCount > parsesBefore
            && cxxImportGroups_[group.primary].headerParseCount
                   - cxxImportGroups_[group.primary].lookupRecoveryParses > *parseBudget;
        if (persistOnSuccess && !error.empty() && !budgetRefused
            && (failureInsideWrapper || failureIsBodyRefusal))
            rememberFailure();
        return false;
}

bool LLVMBackend::RequestGeneratedCxxWrapperUncached(const CxxRequestGroup& group,
                                                     const std::string& wrapperSource,
                                                     const std::string& wrapperName,
                                                     const std::string& cacheTag,
                                                     CSigEntry& signature,
                                                     std::string& error,
                                                     bool persistOnSuccess,
                                                     bool allowIncremental,
                                                     bool* failureInsideWrapper)
{
        llvm::TimeTraceScope scope("RequestGeneratedCxxWrapper", wrapperName);
        error.clear();
        if (failureInsideWrapper != nullptr) *failureInsideWrapper = false;
        const bool emitDefinitions = symbolSink_ == nullptr;
        std::vector<CSigEntry> requestSigs;
        std::vector<CRecordEntry> requestRecords;
        std::string requestBitcode;
        bool cached = false;
        const std::string requestSource = BuildCxxRequestPrologue(group, {}, false) + wrapperSource;
        const std::vector<std::string> requestArgs = BuildCxxRequestClangArgs(group);
        const std::string requestKey =
            CxxTypeRequestCacheKey(group, wrapperName, requestSource, requestArgs, emitDefinitions)
            + "|" + cacheTag + "|FULL";
        CFileSigCacheEntry cachedEntry;
        std::string missReason;
        /*
         * LSP analysis never stores to disk, so its own key only hits memory. It then reads the
         * entry a compile stored for the same wrapper - the signature the compiler binds; the
         * companion bitcode is dropped below.
         */
        if (TryLoadCxxTypeRequestCache(group, requestKey, emitDefinitions, cachedEntry, missReason)
            || (!emitDefinitions
                && TryLoadCxxTypeRequestCache(
                       group,
                       CxxTypeRequestCacheKey(group, wrapperName, requestSource, requestArgs,
                                              /*emitDefinitions*/ true)
                           + "|" + cacheTag + "|FULL",
                       /*emitDefinitions*/ false, cachedEntry, missReason)))
        {
            requestSigs = cachedEntry.sigs;
            requestRecords = cachedEntry.records;
            if (!requestRecords.empty())
                RegisterCRecords(requestRecords, group.headers.front());
            requestBitcode = cachedEntry.cxxBitcode;
            SetCInteropTargetFacts(cachedEntry.longDoubleWidth,
                                   cachedEntry.longDoubleIsIEEEDouble, cachedEntry.targetTriple);
            cached = true;
        }
        if (!cached)
        {
            std::string requestDiagnostics;
            std::vector<std::string> requestKeys;   // FailureKeys of the request's own groups
            std::string failedSource;
            std::string failedSourcePath;
            std::string failedDiagnostics;
            bool incrementalLocationChecked = false;
            bool incrementalErrorsInsideWrapper = false;
            // Every error sits in a template instantiation (a callee body), none in a header's own
            // code.
            bool incrementalErrorsInInstantiations = false;
            // The TU answered with what an earlier request's headers declared; remembered as a
            // negative only when the request's own headers declare nothing of that name.
            bool outsideRequestIncludes = false;
            bool outsideUnbindable = false;
            auto runRequest = [&](bool emit, cflat_cinterop::ExtractResult& out,
                                  std::string& runError) {
                lastCxxRequestDiagnosticGroups_.clear();
                incrementalLocationChecked = false;
                incrementalErrorsInsideWrapper = false;
                incrementalErrorsInInstantiations = false;
                cflat_cinterop::ExtractRequest req;
                req.mainFileName = (std::filesystem::absolute("scratch")
                                    / (wrapperName + ".cpp")).string();
                req.source = BuildCxxRequestPrologue(group, {}, false) + wrapperSource;
                req.cxxMode = true;
                req.cxxImportGroupKey = CxxIncrementalGroupKey(group);
                req.emitDefinitions = emit;
                req.assumeInlineDefinitions = !emit;
                req.skipFunctionBodies = false;
                req.requireInScope = false;
                req.cxxFunctionWrapperNames = { wrapperName };
                req.args = requestArgs;
                AttachCxxHeaderParseGuard(req, group);
                if (UseCxxIncrementalRequests() && allowIncremental)
                {
                    CxxIncrementalGroup* incremental = GetCxxIncrementalGroup(group, runError);
                    if (incremental == nullptr) return false;
                    const std::string wrapperIncludes = BuildCxxRequestIncludes(group);
                    req.source = wrapperIncludes + incremental->UnseenPrefixSource(wrapperSource);
                    req.demandPrefixSource = wrapperSource;
                    req.demandPrefixOffset = wrapperIncludes.size();
                    out = cflat_cinterop::ExtractResult();
                    const bool parsed = incremental->ParseRequest(req, req.source, out, runError);
                    requestDiagnostics = incremental->LastRequestDiagnostics();
                    lastCxxRequestDiagnosticGroups_ =
                        incremental->LastRequestDiagnosticGroups();
                    requestKeys.clear();
                    incrementalErrorsInInstantiations =
                        !incremental->LastRequestDiagnosticGroups().empty();
                    for (const auto& reported : incremental->LastRequestDiagnosticGroups())
                    {
                        if (reported.key.empty()) incrementalErrorsInInstantiations = false;
                        else if (std::find(requestKeys.begin(), requestKeys.end(), reported.key)
                                 == requestKeys.end())
                            requestKeys.push_back(reported.key);
                    }
                    DropKnownCxxInstantiationFailures(incremental->LastRequestDiagnosticGroups(),
                                                      requestDiagnostics, runError, out.firstError,
                                                      out.firstErrorNoViableAtRequest);
                    incrementalLocationChecked = true;
                    incrementalErrorsInsideWrapper = incremental->LastRequestErrorsInsideSourceRange(
                        req.source, req.source);
                    failedSource = req.source;
                    failedSourcePath = req.mainFileName;
                    failedDiagnostics = requestDiagnostics.empty() ? runError : requestDiagnostics;
                    if (!parsed) return false;
                    // The TU keeps headers earlier requests brought in, the result is keyed on this
                    // request's: refuse a wrapper bound through them, as a cold compile would.
                    if (const std::vector<std::string> outside = incremental->UsesOutsideRequestIncludes(
                            wrapperName, req.source, &outsideUnbindable);
                        !outside.empty())
                    {
                        if (verbose)
                            for (const std::string& use : outside)
                                std::cout << std::format("[verbose] C++ wrapper '{}' in '{}' uses '{}', "
                                                         "which its request's includes do not reach\n",
                                                         wrapperName, group.label, use);
                        outsideRequestIncludes = true;
                        incrementalErrorsInsideWrapper = false;
                        runError = std::format("the C++ call uses '{}', which the import lines it "
                                               "is resolved against do not include", outside.front());
                        failedDiagnostics = runError;
                        return false;
                    }
                    if (req.source.find(kCxxWrapperPidDecl) != std::string::npos)
                        incremental->RememberPrefixSource(kCxxWrapperPidDecl);
                    if (req.source.find(CxxClosureWrapperPreamble()) != std::string::npos)
                        incremental->RememberPrefixSource(CxxClosureWrapperPreamble());
                    if (req.source.find(CxxClosureStringWrapperPreamble()) != std::string::npos)
                        incremental->RememberPrefixSource(CxxClosureStringWrapperPreamble());
                    RememberGeneratedCxxRecords(*incremental, wrapperSource);
                    return true;
                }
                // NOINC2: the headers' own body errors are an earlier chunk's in incremental mode.
                req.tolerateBodyErrors = true;
                const std::string pch = EnsureCxxRequestPch(group, req.args);
                if (!pch.empty())
                {
                    req.source = wrapperSource;
                    req.args.push_back("-include-pch");
                    req.args.push_back(pch);
                }
                auto wrapperFound = [&]() {
                    for (const auto& sig : out.sigs)
                        if (sig.name == wrapperName || sig.linkageName == wrapperName) return true;
                    return false;
                };
                const bool ran = cflat_cinterop::ExtractCInterop(req, out, runError);
                failedSource = req.source;
                failedSourcePath = req.mainFileName;
                failedDiagnostics = runError;
                // NOINC2: the one-shot TU's clang text is the cause, as a chunk's diagnostics are.
                requestDiagnostics = ran ? out.firstError : runError;
                requestKeys.clear();
                if (ran && (pch.empty() || wrapperFound())) return ran;
                if (pch.empty()) return false;
                // See RunCxxTypeRequests: a PCH may be recovered into an AST that harvests
                // nothing, so a missing wrapper is retried against the real includes - and the
                // PCH is dropped only if that retry proves the PCH was the reason.
                cflat_cinterop::ExtractRequest full = req;
                full.source = BuildCxxRequestPrologue(group, {}, false) + wrapperSource;
                full.args.resize(full.args.size() - 2);
                out = cflat_cinterop::ExtractResult();
                const bool retryRan = cflat_cinterop::ExtractCInterop(full, out, runError);
                failedSource = full.source;
                failedSourcePath = full.mainFileName;
                failedDiagnostics = runError;
                requestDiagnostics = retryRan ? out.firstError : runError;
                if (retryRan && (!ran || wrapperFound()))
                    DropCxxRequestPch(pch);
                return retryRan;
            };
            cflat_cinterop::ExtractResult probe;
            std::string probeError;
            const bool demandDefault = cacheTag == "DEFAULT";
            if (!runRequest(demandDefault && emitDefinitions, probe, probeError))
            {
                error = FirstCxxErrorLine(probeError);
                pendingCxxWrapperCause_ = requestDiagnostics;
                pendingCxxWrapperDiagnosticGroups_ = lastCxxRequestDiagnosticGroups_;
                pendingCxxWrapperCauseKeys_ = requestKeys;
                pendingCxxWrapperNoViableAtRequest_ = probe.firstErrorNoViableAtRequest;
                if (failureInsideWrapper != nullptr)
                {
                    *failureInsideWrapper = incrementalLocationChecked
                        ? incrementalErrorsInsideWrapper
                        : CxxErrorsAreInsideWrapper(
                            failedDiagnostics.empty() ? probeError : failedDiagnostics,
                            failedSourcePath, failedSource, wrapperSource);
                    // A generated ctor candidate is a closed request: an instantiated ctor-body
                    // error rejects this exact argument/type pair, and the key includes headers.
                    if (!*failureInsideWrapper && wrapperName.starts_with("__cflat_ctor_")
                        && !requestDiagnostics.empty())
                        *failureInsideWrapper = true;
                    // A conversion operator template wrapper is as closed (one receiver, one target):
                    // its instantiated body's refusal is remembered under this compile's failures.
                    if (cacheTag == "CONVERSION_OPERATOR_TEMPLATE" && incrementalLocationChecked
                        && incrementalErrorsInInstantiations)
                        *failureInsideWrapper = true;
                    if (outsideRequestIncludes) *failureInsideWrapper = outsideUnbindable;
                }
                return false;
            }
            auto findWrapper = [&](const cflat_cinterop::ExtractResult& raw)
                -> const cflat_cinterop::RawSig* {
                for (const auto& sig : raw.sigs)
                    if (sig.name == wrapperName || sig.linkageName == wrapperName) return &sig;
                return nullptr;
            };
            const auto* probeSig = findWrapper(probe);
            if (probeSig == nullptr || !probeSig->abi.valid || !probeSig->bindRefusal.empty()
                || !probe.firstError.empty())
            {
                error = FirstCxxErrorLine(!probe.firstError.empty() ? probe.firstError
                    : probeSig != nullptr && !probeSig->bindRefusal.empty()
                        ? probeSig->bindRefusal : probeError);
                if (probeSig != nullptr)
                    pendingCxxWrapperSelectedSymbol_ = probeSig->selectedBodyCalleeSymbol.empty()
                        ? probeSig->selectedCalleeSymbol : probeSig->selectedBodyCalleeSymbol;
                pendingCxxWrapperCause_ = requestDiagnostics;
                pendingCxxWrapperDiagnosticGroups_ = lastCxxRequestDiagnosticGroups_;
                pendingCxxWrapperCauseKeys_ = requestKeys;
                pendingCxxWrapperNoViableAtRequest_ = !probe.firstError.empty()
                    && probe.firstErrorNoViableAtRequest;
                if (failureInsideWrapper != nullptr)
                {
                    *failureInsideWrapper = incrementalLocationChecked
                        ? incrementalErrorsInsideWrapper
                        : CxxErrorsAreInsideWrapper(
                            failedDiagnostics.empty() ? probe.firstError : failedDiagnostics,
                            failedSourcePath, failedSource, wrapperSource);
                    if (!*failureInsideWrapper && wrapperName.starts_with("__cflat_ctor_")
                        && !requestDiagnostics.empty())
                        *failureInsideWrapper = true;
                    // A conversion operator template wrapper is as closed (one receiver, one target):
                    // its instantiated body's refusal is remembered under this compile's failures.
                    if (cacheTag == "CONVERSION_OPERATOR_TEMPLATE" && incrementalLocationChecked
                        && incrementalErrorsInInstantiations)
                        *failureInsideWrapper = true;
                    // A default initializer whose re-read binds differently: remember the verdict.
                    if (wrapperName.starts_with("__cflat_dfi_") && probeSig != nullptr
                        && !probeSig->bindRefusal.empty())
                        *failureInsideWrapper = true;
                }
                if (probeSig != nullptr && !probeSig->refusalCause.empty())
                    pendingCxxWrapperCause_ += "\n" + probeSig->refusalCause;
                return false;
            }
            if (!probe.records.empty())
            {
                MapRawRecords(probe, requestRecords);
                RegisterCRecords(requestRecords, group.headers.front());
            }
            // An on-demand wrapper runs outside any extraction; its types resolve in its group.
            const bool signatureTypesBound = [&] {
                CxxRequestGroupScope signatureScope(*this, activeCxxRequestGroup_ != nullptr
                                                               ? activeCxxRequestGroup_ : &group);
                return RequestCxxSignatureTypes(*probeSig);
            }();
            if (!signatureTypesBound)
            {
                error = "the generated wrapper's return or parameter type is not supported by C++ interop";
                return false;
            }

            cflat_cinterop::ExtractResult raw = std::move(probe);
            if (emitDefinitions && !demandDefault)
            {
                cflat_cinterop::ExtractResult emitted;
                std::string emittedError;
                if (!runRequest(true, emitted, emittedError))
                {
                    error = FirstCxxErrorLine(emittedError);
                    return false;
                }
                const auto* emittedSig = findWrapper(emitted);
                if (emittedSig == nullptr || (emitted.bitcode.empty() && !emitted.demandRecorded))
                {
                    if (emittedSig != nullptr)
                        pendingCxxWrapperSelectedSymbol_ = emittedSig->selectedBodyCalleeSymbol.empty()
                            ? emittedSig->selectedCalleeSymbol : emittedSig->selectedBodyCalleeSymbol;
                    error = FirstCxxErrorLine(emitted.firstError.empty()
                        ? emittedError : emitted.firstError);
                    // NOINC2: a tolerated header body error leaves no first error; the refused
                    // wrapper names it.
                    if (error.empty() && emittedSig != nullptr && !UseCxxIncrementalRequests())
                    {
                        error = FirstCxxErrorLine(emittedSig->bindRefusal);
                        pendingCxxWrapperCause_ = emittedSig->refusalCause;
                        pendingCxxWrapperDiagnosticGroups_.clear();
                        pendingCxxWrapperCauseKeys_.clear();
                    }
                    return false;
                }
                raw = std::move(emitted);
            }
            const auto* finalSig = findWrapper(raw);
            if (finalSig == nullptr || !finalSig->abi.valid)
            {
                error = FirstCxxErrorLine(raw.firstError);
                return false;
            }
            if (!raw.records.empty())
            {
                requestRecords.clear();
                MapRawRecords(raw, requestRecords);
                RegisterCRecords(requestRecords, group.headers.front());
            }
            CSigEntry mapped;
            if (!MapRawSig(*finalSig, mapped) || !mapped.bindRefusal.empty())
            {
                pendingCxxWrapperSelectedSymbol_ = finalSig->selectedBodyCalleeSymbol.empty()
                    ? finalSig->selectedCalleeSymbol : finalSig->selectedBodyCalleeSymbol;
                error = FirstCxxErrorLine(raw.firstError.empty()
                    ? mapped.bindRefusal.get() : raw.firstError);
                return false;
            }
            requestSigs.push_back(std::move(mapped));
            if (requestSigs.size() != 1 || !requestSigs.front().isCxx)
            {
                error = "the generated wrapper was not extracted";
                return false;
            }
            requestBitcode = raw.bitcode;
            SetCInteropTargetFacts(raw);
            CFileSigCacheEntry entry;
            entry.longDoubleWidth = raw.longDoubleWidth;
            entry.longDoubleIsIEEEDouble = raw.longDoubleIsIEEEDouble;
            entry.targetTriple = raw.targetTriple;
            entry.sigs = requestSigs;
            entry.records = requestRecords;
            entry.cxxBitcode = requestBitcode;
            if (raw.demandRecorded)
            {
                entry.cxxDemandGroupKey = CxxIncrementalGroupKey(group);
                entry.cxxDemandReplayChunk = raw.demandReplayChunk;
            }
            StoreCxxTypeRequestCache(group, requestKey, emitDefinitions, std::move(entry),
                                     /*allowDisk*/ raw.firstError.empty() && persistOnSuccess,
                                     /*allowDiskReason*/ !persistOnSuccess
                                         ? "incomplete generated prefix"
                                         : (raw.firstError.empty() ? nullptr
                                                                    : "rejected clang error"));
        }
        if (requestSigs.size() != 1 || !requestSigs.front().isCxx)
        {
            error = "the generated wrapper was not extracted";
            return false;
        }
        if (!emitDefinitions) requestBitcode.clear();
        RequestCxxSignatureTypes(requestSigs);
        if (cached)
            RebindCxxCachedSignatures(requestSigs);
        if (emitDefinitions) AdoptCxxCompanionBitcode(requestBitcode);
        signature = std::move(requestSigs.front());
        return true;
}

std::vector<LLVMBackend::CxxImplicitArgumentCandidate>
LLVMBackend::CollectCxxImplicitArgumentCandidates(
        const std::string& functionName, const std::vector<NamedVariable>& arguments)
{
        auto trim = [](std::string text) {
            while (!text.empty() && std::isspace((unsigned char)text.front())) text.erase(text.begin());
            while (!text.empty() && std::isspace((unsigned char)text.back())) text.pop_back();
            return text;
        };
        auto hasOuterReference = [&](const std::string& raw) {
            std::string text = trim(raw);
            return !text.empty() && (text.back() == '&' || text.back() == '*');
        };
        auto withoutOuterReference = [&](std::string raw) {
            raw = trim(std::move(raw));
            while (!raw.empty() && (raw.back() == '&' || raw.back() == '*'))
            {
                raw.pop_back();
                raw = trim(std::move(raw));
            }
            for (const char* prefix : { "const ", "volatile ", "class ", "struct ", "union " })
                if (raw.starts_with(prefix))
                {
                    raw.erase(0, std::strlen(prefix));
                    raw = trim(std::move(raw));
                }
            return raw;
        };
        auto squeeze = [](const std::string& text) {
            return SqueezeCxxSpelling(text);
        };

        auto argumentType = [&](const NamedVariable& arg) {
            TypeAndValue type = CxxFixedArrayDecayType(arg);
            if (!arg.LiteralIdentity.empty())
                type.TypeName = arg.LiteralIdentity;
            // The declared primitive identity outranks the machine-type guess below, which
            // cannot tell `char` from `i8` or `long` from `i64`.
            if (type.TypeName.empty())
                type.TypeName = DeclaredPrimitiveIdentityForCxxArgument(arg, arg.BaseType);
            if (type.TypeName.empty())
            {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                if (constant != nullptr && IsStringLiteralConstant(constant))
                {
                    type.TypeName = "char";
                    type.Pointer = true;
                }
                else if (arg.BaseType != nullptr && arg.BaseType->isFloatTy())
                    type.TypeName = "float";
                else if (arg.BaseType != nullptr && arg.BaseType->isDoubleTy())
                    type.TypeName = "double";
                else if (arg.BaseType != nullptr && arg.BaseType->isIntegerTy())
                {
                    const unsigned bits = arg.BaseType->getIntegerBitWidth();
                    type.TypeName = bits == 1 ? "bool" : bits <= 8 ? "i8" : bits <= 16 ? "short"
                        : bits <= 32 ? "int" : "i64";
                }
                else if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(arg.BaseType))
                    type.TypeName = st->getName().str();
                if (type.TypeName.empty()) type.TypeName = arg.InferSourceTypeName;
            }
            type.IsScopedEnum = type.IsScopedEnum || IsScopedEnumTypeName(type.TypeName);
            return type;
        };

        auto targetClassIdentity = [&](const std::string& raw) {
            TypeAndValue mapped;
            bool foreign = false;
            if (TryMapCxxForeignSpelling(raw, mapped, foreign) && foreign
                && IsCxxRecord(mapped.TypeName))
                return mapped.TypeName;
            const std::string identity = CanonicalCxxForeignIdentity(withoutOuterReference(raw));
            return IsCxxRecord(identity) ? identity : std::string();
        };
        auto isStringLike = [&](const std::string& raw) {
            if (hasOuterReference(raw)) return false;
            const std::string base = withoutOuterReference(raw);
            return base == "std::string" || base.ends_with("::string")
                || base.find("basic_string<") != std::string::npos;
        };
        auto sourceClassSpelling = [&](const NamedVariable& arg, TypeAndValue& type) {
            type = argumentType(arg);
            if (type.TypeName.empty() || type.Pointer || !IsCxxRecord(type.TypeName)) return std::string();
            std::string spelling;
            return CxxSpellingForCflatType(type.TypeName, spelling) ? spelling : std::string();
        };
        auto isAllowedConversion = [&](const NamedVariable& arg, const std::string& raw) {
            if (arg.TypeAndValue.TypeName.empty() && !arg.TypeAndValue.Pointer
                && arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()
                && IsTopLevelStdFunctionSpelling(raw))
                return true;
            TypeAndValue source;
            const bool charPointer = [&] {
                source = argumentType(arg);
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                return (constant != nullptr && IsStringLiteralConstant(constant))
                    || (source.Pointer && source.TypeName == "char");
            }();
            if (isStringLike(raw) && charPointer) return true;
            if (source.IsScopedEnum)
            {
                TypeAndValue targetType;
                if (!MapCTypeToTypeAndValue(raw, targetType, true)
                    || targetType.Pointer || !IsCxxRecord(targetType.TypeName))
                    return false;
                TryBindRefusedCxxMember(targetType.TypeName, "__ctor", 1);
                std::string why;
                return SelectCxxConstructor(targetType.TypeName, { source }, why,
                                            /*allowNumericConversions*/ true, nullptr,
                                            /*allowExplicit*/ false) != nullptr;
            }
            const std::string target = targetClassIdentity(raw);
            const std::string trimmedRaw = trim(raw);
            if (!target.empty() && source.TypeName != target && IsCxxRecord(source.TypeName)
                && (trimmedRaw.ends_with("&") || trimmedRaw.ends_with("*")))
            {
                uint64_t offset = 0;
                bool inaccessible = false;
                if (trimmedRaw.ends_with("&") && !trimmedRaw.ends_with("&&")
                    && !source.Pointer && FindCxxValueBaseOffset(source.TypeName, target,
                                                                   offset, inaccessible, nullptr))
                    return true;
                if (trimmedRaw.ends_with("*") && source.Pointer
                    && FindCxxBaseOffset(source.TypeName, target, offset, inaccessible))
                    return true;
            }
            if (hasOuterReference(raw)) return false;
            if (target.empty() || source.Pointer || source.TypeName.empty()
                || !IsCxxRecord(source.TypeName) || source.IsInterface)
                return false;
            std::string targetSpelling;
            std::string sourceSpelling = sourceClassSpelling(arg, source);
            if (sourceSpelling.empty()) return false;
            if (CxxSpellingForCflatType(target, targetSpelling))
                return squeeze(targetSpelling) != squeeze(sourceSpelling);
            return target != source.TypeName;
        };
        auto parameterMatches = [&](const NamedVariable& arg, const std::string& raw) {
            TypeAndValue source = argumentType(arg);
            TypeAndValue target;
            if (!MapCTypeToTypeAndValue(raw, target, true)) return false;
            if (source.TypeName == target.TypeName && source.Pointer == target.Pointer
                && source.ElemPointer == target.ElemPointer)
                return true;
            if (!source.Pointer && target.Pointer && hasOuterReference(raw)
                && IsCxxRecord(source.TypeName) && target.TypeName == source.TypeName)
                return true;
            if (IsCxxRecord(source.TypeName) && IsCxxRecord(target.TypeName))
            {
                std::string sourceSpelling;
                std::string targetSpelling;
                if (CxxSpellingForCflatType(source.TypeName, sourceSpelling)
                    && CxxSpellingForCflatType(target.TypeName, targetSpelling))
                    return squeeze(sourceSpelling) == squeeze(targetSpelling);
            }
            return false;
        };

        std::vector<CxxImplicitArgumentCandidate> candidates;
        auto candidateFits = [&](CxxImplicitArgumentCandidate& candidate) {
            if (candidate.parameterTypes.size() != arguments.size()) return false;
            if (candidate.instanceMember && !arguments.empty()
                && candidate.refQualifier != cflat_cinterop::CxxRefQualifierNone)
            {
                const bool receiverRvalue = IsCxxObjectRvalue(arguments.front());
                if ((candidate.refQualifier == cflat_cinterop::CxxRefQualifierLValue
                     && receiverRvalue
                     && (!candidate.constMember || candidate.volatileMember))
                    || (candidate.refQualifier == cflat_cinterop::CxxRefQualifierRValue
                        && !receiverRvalue))
                    return false;
            }
            bool hasConversion = false;
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                // A C++ member's implicit object argument is already the receiver selected by
                // CFlat. User-defined conversions never apply to it.
                if (candidate.instanceMember && i == 0) continue;
                if (isAllowedConversion(arguments[i], candidate.parameterTypes[i]))
                {
                    hasConversion = true;
                    continue;
                }
                if (!parameterMatches(arguments[i], candidate.parameterTypes[i])) return false;
            }
            return hasConversion;
        };

        auto receiverType = [&] {
            if (arguments.empty()) return std::string();
            TypeAndValue type = argumentType(arguments.front());
            if (type.Pointer && !type.ElemPointer) return type.TypeName;
            return type.TypeName;
        };
        std::set<std::string> seenLinkage;
        auto addMembers = [&](const std::string& owner, const std::string& memberName,
                              bool staticOnly) {
            std::function<void(const std::string&, std::set<std::string>&)> visit;
            visit = [&](const std::string& typeName, std::set<std::string>& seen) {
                if (!seen.insert(typeName).second) return;
                auto record = cxxRecordEntries_.find(typeName);
                if (record == cxxRecordEntries_.end()) return;
                std::string ownerSpelling;
                if (!CxxSpellingForCflatType(owner, ownerSpelling)) return;
                for (const auto& member : Pin(record->second.members))
                {
                    // A using-declaration lists the base member here too; one candidate per member.
                    if (member.name == memberName && !member.linkageName.empty()
                        && !seenLinkage.insert(member.linkageName).second)
                        continue;
                    if (member.name != memberName
                        || member.access != cflat_cinterop::AccessPublic || member.isDeleted
                        || member.variadic || member.kind == cflat_cinterop::RawCxxMember::Constructor
                        || (staticOnly
                            ? member.kind != cflat_cinterop::RawCxxMember::StaticMethod
                            : member.kind != cflat_cinterop::RawCxxMember::Instance))
                        continue;
                    CxxImplicitArgumentCandidate candidate;
                    candidate.lookupName = staticOnly ? owner + "." + memberName : memberName;
                    candidate.ownerType = owner;
                    candidate.ownerSpelling = ownerSpelling;
                    candidate.targetName = member.name;
                    candidate.parameterTypes = member.paramTypes;
                    candidate.instanceMember = !staticOnly;
                    candidate.staticMember = staticOnly;
                    candidate.constMember = member.isConst;
                    candidate.volatileMember = member.isVolatile;
                    candidate.refQualifier = member.refQualifier;
                    candidate.isNoexcept = member.isNoexcept;
                    candidate.file = member.file;
                    candidate.line = member.line;
                    if (candidateFits(candidate)) candidates.push_back(std::move(candidate));
                }
                for (const auto& base : record->second.bases)
                    if (base.access == cflat_cinterop::AccessPublic)
                    {
                        const std::string baseName = ResolveCxxBaseIdentity(base);
                        if (!baseName.empty()) visit(baseName, seen);
                    }
            };
            std::set<std::string> seen;
            seenLinkage.clear();
            visit(owner, seen);
        };

        const std::string receiver = receiverType();
        if (!receiver.empty() && IsCxxRecord(receiver))
            addMembers(receiver, functionName, false);
        if (const size_t dot = functionName.rfind('.'); dot != std::string::npos)
        {
            const std::string owner = functionName.substr(0, dot);
            const std::string member = functionName.substr(dot + 1);
            if (IsCxxRecord(owner)) addMembers(owner, member, true);
        }

        if (auto freeIt = cxxFunctionSignatures_.find(functionName);
            freeIt != cxxFunctionSignatures_.end())
            for (const auto& stored : freeIt->second)
            {
                if (!stored.isCxx || stored.paramSpellings.size() != arguments.size()) continue;
                CxxImplicitArgumentCandidate candidate;
                candidate.lookupName = functionName;
                candidate.targetName = stored.name;
                candidate.parameterTypes = stored.paramSpellings;
                candidate.isNoexcept = stored.isNoexcept;
                candidate.file = stored.file;
                candidate.line = stored.line;
                if (candidateFits(candidate)) candidates.push_back(std::move(candidate));
            }
        return candidates;
}

bool LLVMBackend::EmitCxxImplicitArgumentConversions(
        const std::string& functionName, const std::vector<NamedVariable>& arguments,
        const std::vector<CxxImplicitArgumentCandidate>& candidates)
{
        struct ActualArgument
        {
            std::string spelling;
            std::string expression;
        };

        auto argumentType = [&](const NamedVariable& arg) {
            TypeAndValue type = CxxFixedArrayDecayType(arg);
            if (!arg.LiteralIdentity.empty())
                type.TypeName = arg.LiteralIdentity;
            // The declared primitive identity outranks the machine-type guess below, which
            // cannot tell `char` from `i8` or `long` from `i64`.
            if (type.TypeName.empty())
                type.TypeName = DeclaredPrimitiveIdentityForCxxArgument(arg, arg.BaseType);
            if (type.TypeName.empty())
            {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                if (constant != nullptr && IsStringLiteralConstant(constant))
                {
                    type.TypeName = "char";
                    type.Pointer = true;
                }
                else if (arg.BaseType != nullptr && arg.BaseType->isFloatTy())
                    type.TypeName = "float";
                else if (arg.BaseType != nullptr && arg.BaseType->isDoubleTy())
                    type.TypeName = "double";
                else if (arg.BaseType != nullptr && arg.BaseType->isIntegerTy())
                {
                    const unsigned bits = arg.BaseType->getIntegerBitWidth();
                    type.TypeName = bits == 1 ? "bool" : bits <= 8 ? "i8" : bits <= 16 ? "short"
                        : bits <= 32 ? "int" : "i64";
                }
                else if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(arg.BaseType))
                    type.TypeName = st->getName().str();
                if (type.TypeName.empty()) type.TypeName = arg.InferSourceTypeName;
            }
            return type;
        };
        auto actualArgument = [&](const NamedVariable& arg, size_t parameterIndex)
            -> std::optional<ActualArgument> {
            // A `D[2][2]` decays to `D(*)[2]`, not to the `D*` its flattened decay spells.
            TypeAndValue multiDim = RowAsFixedArray(
                arg.HasOriginalArgumentType ? arg.OriginalArgumentType.get() : arg.TypeAndValue);
            if (multiDim.TypeName.empty()) multiDim.TypeName = arg.InferSourceTypeName;
            if (multiDim.ConstArraySize > 0 && !multiDim.Rare.get().ConstInnerDimensions.empty()
                && !multiDim.Pointer && IsCxxRecord(multiDim.TypeName))
                return std::nullopt;
            TypeAndValue type = argumentType(arg);
            if (type.TypeName.empty() && !type.Pointer && arg.Primary != nullptr
                && arg.Primary->getType()->isPointerTy())
                return ActualArgument{ "std::nullptr_t", "p" + std::to_string(parameterIndex) };
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
            const bool stringLiteral = constant != nullptr && IsStringLiteralConstant(constant);
            if (stringLiteral || (type.Pointer && type.TypeName == "char"))
                return ActualArgument{ "const char *", "p" + std::to_string(parameterIndex) };

            if (type.TypeName.empty()) return std::nullopt;
            std::string cflatType = type.TypeName;
            if (type.Pointer)
            {
                cflatType += "*";
                if (type.ValuePointerDepth() >= 3) cflatType.append(type.ValuePointerDepth() - 1, '*');
                else if (type.ElemPointer) cflatType += "*";
            }
            std::string spelling;
            if (!CxxSpellingForCflatType(cflatType, spelling)) return std::nullopt;
            const bool classValue = !type.Pointer && IsCxxRecord(type.TypeName)
                && !type.IsInterface;
            if (!classValue)
                return ActualArgument{ spelling, "p" + std::to_string(parameterIndex) };

            const bool rvalue = IsCxxRvalueReferenceArgument(arg);
            if (rvalue)
            {
                const std::string cvRvalue = arg.TypeAndValue.IsConstObject() || arg.TypeAndValue.CxxConstRef()
                    ? "const " : "";
                return ActualArgument{ cvRvalue + spelling + " &&",
                    "static_cast<" + cvRvalue + spelling + " &&>(p" + std::to_string(parameterIndex) + ")" };
            }
            // CVTIE r2: a known-const object is spelled so clang sees only its const operators.
            const std::string cv = arg.TypeAndValue.IsConstObject() || arg.TypeAndValue.CxxConstRef()
                ? "const " : "";
            return ActualArgument{ cv + spelling + " &",
                "p" + std::to_string(parameterIndex) };
        };

        auto candidateDescription = [&](const CxxImplicitArgumentCandidate& candidate) {
            std::string result = candidate.lookupName + "(";
            for (size_t i = candidate.instanceMember ? 1u : 0u;
                 i < candidate.parameterTypes.size(); ++i)
                result += (i == (candidate.instanceMember ? 1u : 0u) ? "" : ", ")
                    + candidate.parameterTypes[i];
            return result + ")";
        };

        bool newlyBound = false;
        std::map<std::string, std::vector<const CxxImplicitArgumentCandidate*>> wrapperTargets;
        for (const CxxImplicitArgumentCandidate& candidate : candidates)
        {
            std::vector<ActualArgument> candidateActuals;
            candidateActuals.reserve(arguments.size());
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                if (candidate.instanceMember && i == 0)
                {
                    candidateActuals.push_back({ std::string(candidate.constMember ? "const " : "")
                                                    + (candidate.volatileMember ? "volatile " : "")
                                                    + candidate.ownerSpelling + " *",
                                                "p0" });
                    continue;
                }
                auto actual = actualArgument(arguments[i], i);
                if (!actual.has_value())
                {
                    candidateActuals.clear();
                    break;
                }
                candidateActuals.push_back(std::move(*actual));
            }
            if (candidateActuals.size() != arguments.size()) continue;

            std::string target;
            // An && member is only reachable through an xvalue; `p0->` would name the & twin.
            if (candidate.instanceMember
                && candidate.refQualifier == cflat_cinterop::CxxRefQualifierRValue)
                target = "static_cast<" + std::string(candidate.constMember ? "const " : "")
                    + (candidate.volatileMember ? "volatile " : "") + candidate.ownerSpelling
                    + " &&>(*p0)." + candidate.targetName + "(";
            else if (candidate.instanceMember)
                target = "p0->" + candidate.targetName + "(";
            else if (candidate.staticMember)
                target = candidate.ownerSpelling + "::" + candidate.targetName + "(";
            else
                target = CxxNameFromCflat(candidate.targetName) + "(";
            for (size_t i = candidate.instanceMember ? 1u : 0u; i < candidateActuals.size(); ++i)
            {
                if (i != (candidate.instanceMember ? 1u : 0u)) target += ", ";
                target += candidateActuals[i].expression;
            }
            target += ")";

            std::string hashKey = "implicit-cxx-argument";
            hashKey += candidate.lookupName;
            hashKey += candidate.ownerSpelling;
            hashKey += target;
            // CVTIE: the body is one C++ call clang resolves itself, so sibling overloads that spell the
            // same call share one wrapper; a wrapper per candidate tied with itself in overload ranking.
            for (const auto& actual : candidateActuals) hashKey += actual.spelling;
            const uint64_t hash = HashWrapperKey(hashKey);
            const std::string wrapperName = std::format("__cflat_udc_{:016x}", hash);
            wrapperTargets[wrapperName].push_back(&candidate);
            bool alreadyBound = false;
            if (auto fit = functionTable.find(candidate.lookupName); fit != functionTable.end())
                for (const auto& symbol : fit->second)
                    if (symbol.External && symbol.UniqueName == wrapperName)
                    { alreadyBound = true; break; }
            if (alreadyBound) continue;

            std::string wrapperSource = "extern \"C\" __attribute__((weak)) decltype(auto) " + wrapperName + "(";
            for (size_t i = 0; i < candidateActuals.size(); ++i)
            {
                if (i != 0) wrapperSource += ", ";
                wrapperSource += candidateActuals[i].spelling + " p" + std::to_string(i);
            }
            wrapperSource += ")";
            // CVTIE: the shared wrapper may call any sibling; noexcept only when every one is.
            if (std::all_of(candidates.begin(), candidates.end(),
                            [](const CxxImplicitArgumentCandidate& c) { return c.isNoexcept; }))
                wrapperSource += " noexcept";
            wrapperSource += " { return " + target + "; }\n";

            size_t groupIndex = static_cast<size_t>(-1);
            if (candidate.instanceMember || candidate.staticMember)
            {
                auto groupIt = cxxTypeOwnerGroup_.find(candidate.ownerType);
                if (groupIt == cxxTypeOwnerGroup_.end()) continue;
                groupIndex = groupIt->second;
            }
            else
            {
                auto groupIt = cxxFunctionOwnerGroup_.find(candidate.lookupName);
                if (groupIt == cxxFunctionOwnerGroup_.end()) continue;
                groupIndex = groupIt->second;
            }
            CxxRequestGroup group = (candidate.instanceMember || candidate.staticMember)
                ? MakeCxxClassRequestGroup(groupIndex, candidate.ownerType)
                : MakeCxxRequestGroup(groupIndex, {});
            if (group.headers.empty()) continue;
            CxxRequestGroupScope groupScope(*this, &group);
            CSigEntry bound;
            std::string wrapperError;
            if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                             "IMPLICIT_ARGUMENT_CONVERSION", bound, wrapperError))
            {
                if (wrapperError.find("ambiguous") != std::string::npos)
                {
                    std::string names;
                    for (const auto& item : candidates)
                        names += (names.empty() ? "" : ", ") + candidateDescription(item);
                    LogError(std::format("ambiguous C++ call to '{}': candidates {}",
                                         functionName, names));
                }
                else
                {
                    if (verbose)
                        std::cout << std::format(
                            "[verbose]   C++ implicit conversion wrapper {} not bound: {}\n",
                            wrapperName, wrapperError);
                    if (std::string cause = CxxFirstDiagnosticLine(wrapperError); !cause.empty())
                        cxxImplicitConversionRefusal_ = std::format(
                            "clang rejected the call through '{}' (clang: {})",
                            candidateDescription(candidate), cause);
                }
                continue;
            }
            bound.name = candidate.lookupName;
            // The refusal map is keyed by name: park the callee's own entry so the wrapper's
            // reason is the one read back, then put it back.
            std::optional<std::string> calleeRefusal;
            if (auto rit = cxxBindingRefusals_.find(bound.name); rit != cxxBindingRefusals_.end())
            {
                calleeRefusal = std::move(rit->second);
                cxxBindingRefusals_.erase(rit);
            }
            RegisterCSignatures({ bound }, candidate.file.empty() ? group.headers.front() : candidate.file);
            std::string wrapperRefusal;
            if (auto rit = cxxBindingRefusals_.find(bound.name); rit != cxxBindingRefusals_.end())
                wrapperRefusal = rit->second;
            if (calleeRefusal.has_value()) cxxBindingRefusals_[bound.name] = std::move(*calleeRefusal);
            bool registered = false;
            if (auto fit = functionTable.find(candidate.lookupName); fit != functionTable.end())
                for (auto& symbol : fit->second)
                    if (symbol.External && symbol.UniqueName == wrapperName)
                    {
                        symbol.CxxRefQualifier = candidate.refQualifier;
                        // A member wrapper's p0 is the implicit object: rank it by the member's cv.
                        if (candidate.instanceMember && !symbol.Parameters.empty())
                        {
                            symbol.CxxConst = candidate.constMember;
                            symbol.CxxVolatile = candidate.volatileMember;
                            symbol.Parameters.front().VariableName = "this";
                        }
                        registered = true;
                        break;
                    }
            // A refused wrapper is invisible to overload resolution; keep its reason (last attempt
            // wins) for this call's "no overload" diagnostic instead of leaving it to -v.
            if (!registered && !wrapperRefusal.empty())
                cxxImplicitConversionRefusal_ = std::move(wrapperRefusal);
            newlyBound = newlyBound || registered;
        }
        // ADLCONV: clang initializes a by-value class parameter from `operator T()` in the caller's
        // full-expression. Record those slots of a wrapper whose call has one C++ target.
        for (const auto& [wrapperName, targets] : wrapperTargets)
        {
            cxxUdcByValueClassArgs_.erase(wrapperName);
            if (targets.size() != 1) continue;
            const CxxImplicitArgumentCandidate& candidate = *targets.front();
            std::vector<std::pair<size_t, std::string>> slots;
            for (size_t i = candidate.instanceMember ? 1u : 0u; i < arguments.size(); ++i)
            {
                const std::string& raw = candidate.parameterTypes[i];
                if (raw.find_first_of("&*") != std::string::npos) continue;
                TypeAndValue target;
                if (!MapCTypeToTypeAndValue(raw, target, /*cxxBoundary*/ true) || target.Pointer
                    || target.ElemPointer || !IsCxxRecord(target.TypeName))
                    continue;
                const TypeAndValue source = argumentType(arguments[i]);
                if (source.Pointer || source.IsInterface || !IsCxxRecord(source.TypeName)
                    || ResolveTypeAlias(source.TypeName) == ResolveTypeAlias(target.TypeName)
                    || !CxxByValueOperatorReachesClass(source.TypeName, target.TypeName))
                    continue;
                slots.emplace_back(i, target.TypeName);
            }
            if (!slots.empty()) cxxUdcByValueClassArgs_[wrapperName] = std::move(slots);
        }
        return newlyBound;
}

bool LLVMBackend::TryBindCxxImplicitArgumentConversions(
        const std::string& functionName, const std::vector<NamedVariable>& arguments)
{
        cxxImplicitConversionRefusal_.clear();
        // A const-twin group name (receiver cv redirect) hides the member name the implicit
        // conversion wrappers are looked up and registered under; bind under the bare name.
        const std::string bareName = StripCxxConstTwin(functionName);
        std::vector<CxxImplicitArgumentCandidate> candidates =
            CollectCxxImplicitArgumentCandidates(bareName, arguments);
        if (candidates.empty()) return false;
        return EmitCxxImplicitArgumentConversions(bareName, arguments, candidates);
}

bool LLVMBackend::TryBindCxxImplicitDefaultCtor(const std::string& typeName, std::string& error)
{
        error.clear();
        EnsureCxxRecordProjected(typeName, false);
        auto infoIt = cxxClasses_.find(typeName);
        auto recordIt = cxxRecordEntries_.find(typeName);
        if (infoIt == cxxClasses_.end() || recordIt == cxxRecordEntries_.end()) return false;
        if (CxxDefaultCtorAmbiguityError(typeName, error)) return false;
        if (FindCxxDefaultCtor(typeName) != nullptr) return true;

        const bool hasUserDeclaredCtor = std::any_of(recordIt->second.members.begin(),
                                                     recordIt->second.members.end(),
            [](const auto& member) {
                return member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && !member.isImplicit;
            });
        const bool hasPublicDefaultCtor = std::any_of(recordIt->second.members.begin(),
                                                       recordIt->second.members.end(),
            [](const auto& member) {
                return member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && member.isDefaultCtor && !member.isDeleted
                    && member.access == cflat_cinterop::AccessPublic;
            });
        // A user constructor callable with no arguments only via defaults cflat cannot pass
        // (`Buf(const Alloc& a = Alloc())`) is still the default ctor; clang applies them.
        const bool hasPublicDefaultedArgCtor = std::any_of(recordIt->second.members.begin(),
                                                           recordIt->second.members.end(),
            [](const auto& member) {
                return member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && !member.isImplicit && member.isDefaultCtor && !member.isDeleted
                    && member.paramTypes.size() > 1
                    && member.access == cflat_cinterop::AccessPublic;
            });
        const bool hasNonPublicDefaultCtor = std::any_of(recordIt->second.members.begin(),
                                                         recordIt->second.members.end(),
            [](const auto& member) {
                return member.kind == cflat_cinterop::RawCxxMember::Constructor
                    && member.isDefaultCtor
                    && member.access != cflat_cinterop::AccessPublic;
            });
        if (!recordIt->second.hasDefaultCtor || recordIt->second.hasDeletedDefaultCtor
            || (hasUserDeclaredCtor && !hasPublicDefaultedArgCtor && !hasPublicDefaultCtor)
            || hasNonPublicDefaultCtor)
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
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName);
        if (group.headers.empty())
        {
            error = "the C++ class's import group is unavailable";
            return false;
        }

        const uint64_t hash = HashWrapperKey(typeName + "|implicit-default-ctor|" + ownerSpelling);
        const std::string wrapperName = std::format("__cflat_implicit_ctor_{:016x}", hash);
        const std::string wrapperSource = "#include <new>\nextern \"C\" __attribute__((weak)) void " + wrapperName + "("
            + ownerSpelling + " * p) { ::new (p) " + ownerSpelling + "(); }\n";
        // `::new`: a class-scope operator new hides the global placement form (C++ name lookup).
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                        "IMPLICIT_DEFAULT_CTOR", signature, error))
        {
            // The wrapper's raw clang parse diagnostic keeps the "clang: " form (ruling 2026-09-27).
            // An already-demanded body reports its full multi-line text, so compare the first line.
            if (const std::string raw = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
                !raw.empty() && !error.starts_with("clang: ") && CxxFirstDiagnosticLine(error) == raw)
                error = "clang: " + error;
            return false;
        }
        if (signature.params.size() != 1)
        {
            error = "the generated C++ default constructor wrapper has an unexpected signature";
            return false;
        }

        CxxClassInfo::Structor ctor;
        ctor.linkageName = wrapperName;
        ctor.params = signature.params;
        ctor.ret = signature.ret;
        ctor.isDefaultCtor = true;
        ctor.isNoexcept = signature.isNoexcept;
        ctor.access = cflat_cinterop::AccessPublic;
        ctor.abi = signature.abi;
        infoIt->second.constructors.push_back(std::move(ctor));
        return true;
}

bool LLVMBackend::HasUnavailableNestedCxxDefault(const std::string& typeName,
                                                  std::string* unavailableType,
                                                  bool checkCxxType)
{
        if (IsCxxRecord(typeName))
        {
            if (!checkCxxType) return false;
            if (!(CxxElementNeedsDefaultConstruction(typeName)
                  || HasNonPublicCxxDefaultCtor(typeName)))
                return false;
            std::string error;
            TryBindCxxImplicitDefaultCtor(typeName, error);
            if (!error.empty() || FindCxxDefaultCtor(typeName) == nullptr)
            {
                if (unavailableType != nullptr) *unavailableType = typeName;
                return true;
            }
            return false;
        }
        if (GetFunction(typeName) == nullptr)
            return false;
        if (HasNoArgListConstructor(typeName)) return false;
        for (const auto& field : GetDataStructure(typeName).StructFields)
        {
            if (field.Pointer || field.BraceInitializer != nullptr
                || field.HasEmptyBareBraceInitializer
                || (field.Initializer != nullptr && field.Initializer->Default() == nullptr))
                continue;
            if (HasUnavailableNestedCxxDefault(field.TypeName, unavailableType, true))
                return true;
        }
        return false;
}

/*
 * Move construction for a class whose record lists no move or copy constructor cflat can call.
 * A constructor TEMPLATE is never listed as one (MSVC STL spells `unique_ptr(unique_ptr&&)` as a
 * template constrained on the deleter), yet C++ picks it for an rvalue. Let clang do that overload
 * resolution in a generated wrapper; a class that really cannot be moved fails to compile there,
 * and the caller keeps its own diagnostic.
 */
const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::TryBindCxxGeneratedMoveCtor(
        const std::string& typeName)
{
        auto infoIt = cxxClasses_.find(typeName);
        if (infoIt == cxxClasses_.end()) return nullptr;
        std::string ownerSpelling;
        if (!CxxSpellingForCflatType(typeName, ownerSpelling)) return nullptr;
        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end()) return nullptr;
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName);
        if (group.headers.empty()) return nullptr;

        const uint64_t hash = HashWrapperKey(typeName + "|generated-move-ctor|" + ownerSpelling);
        const std::string wrapperName = std::format("__cflat_move_ctor_{:016x}", hash);
        const std::string wrapperSource = "#include <new>\nextern \"C\" __attribute__((weak)) void " + wrapperName + "("
            + ownerSpelling + " * p0, " + ownerSpelling + " * p1) { new (p0) " + ownerSpelling
            + "(static_cast<" + ownerSpelling + " &&>(*p1)); }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName,
                                        "GENERATED_MOVE_CTOR", signature, error))
        {
            if (verbose)
                std::cout << std::format("[verbose]   C++ move constructor wrapper for {} not bound: {}\n",
                                         typeName, FirstCxxErrorLine(error));
            return nullptr;
        }
        if (signature.params.size() != 2) return nullptr;

        CxxClassInfo::Structor ctor;
        ctor.linkageName = wrapperName;
        ctor.params = signature.params;
        ctor.ret = signature.ret;
        ctor.isMoveCtor = true;
        ctor.isNoexcept = signature.isNoexcept;
        ctor.access = cflat_cinterop::AccessPublic;
        ctor.abi = signature.abi;
        infoIt->second.constructors.push_back(std::move(ctor));
        return &infoIt->second.constructors.back();
}

/*
 * Construction (or assignment) of a C++ class from the xvalue a `T&&` / `const T&&` call returns.
 * cflat never picks the special member itself: clang's overload resolution does, in a generated
 * wrapper over `static_cast<cv T&&>(*src)`, so a const xvalue binds `const T&&` / `const T&`, a
 * deleted-by-default move is skipped, and a selected deleted member fails there. Its first
 * diagnostic is the refusal, prefixed "clang: ". Construction is COPY-initialization (`T x =
 * xvalue;`, the return of a lambda whose prvalue is elided into the slot), so an `explicit`
 * move constructor loses to the copy constructor exactly as in C++.
 */
const LLVMBackend::CxxClassInfo::Structor* LLVMBackend::RequestCxxXvalueTransfer(
        const std::string& typeName, bool constSource, bool assignment, std::string& refusal)
{
        auto infoIt = cxxClasses_.find(typeName);
        std::string ownerSpelling;
        if (infoIt == cxxClasses_.end() || !CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            refusal = "the C++ class type is not registered";
            return nullptr;
        }
        const std::string key = std::string(assignment ? "assign" : "init")
            + (constSource ? "|const" : "");
        if (auto known = infoIt->second.xvalueTransfers.find(key);
            known != infoIt->second.xvalueTransfers.end())
            return &known->second;
        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        CxxRequestGroup group = groupIt == cxxTypeOwnerGroup_.end()
            ? CxxRequestGroup{} : MakeCxxClassRequestGroup(groupIt->second, typeName);
        if (group.headers.empty())
        {
            refusal = "the C++ class's import group is unavailable";
            return nullptr;
        }
        const std::string source = (constSource ? "const " : "") + ownerSpelling;
        const std::string xvalue = "static_cast<" + source + " &&>(*p1)";
        const uint64_t hash
            = HashWrapperKey(typeName + "|xvalue-copyinit-" + key + "|" + ownerSpelling);
        const std::string wrapperName = std::format("__cflat_xvalue_{}_{:016x}",
                                                    assignment ? "assign" : "ctor", hash);
        const std::string wrapperSource = "#include <new>\nextern \"C\" __attribute__((weak)) void "
            + wrapperName + "(" + ownerSpelling + " * p0, " + source + " * p1) { "
            + (assignment ? "*p0 = " + xvalue + ";"
                          : "new (p0) " + ownerSpelling + "([&]() -> " + ownerSpelling
                                + " { return " + xvalue + "; }());")
            + " }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "XVALUE_TRANSFER",
                                        signature, error)
            || signature.params.size() != 2)
        {
            std::string cause = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
            if (cause.empty()) cause = FirstCxxErrorLine(error);
            if (cause.empty()) cause = "the generated C++ wrapper has an unexpected signature";
            refusal = cause.starts_with("clang: ") ? cause : "clang: " + cause;
            return nullptr;
        }
        CxxClassInfo::Structor st;
        st.linkageName = wrapperName;
        st.params = signature.params;
        st.ret = signature.ret;
        st.isNoexcept = signature.isNoexcept;
        st.access = cflat_cinterop::AccessPublic;
        st.abi = signature.abi;
        return &(infoIt->second.xvalueTransfers[key] = std::move(st));
}

bool LLVMBackend::EmitCxxXvalueTransfer(const std::string& typeName, llvm::Value* dest,
                                        llvm::Value* src, bool constSource, bool assignment,
                                        std::string& refusal)
{
        std::string cause;
        const CxxClassInfo::Structor* transfer
            = RequestCxxXvalueTransfer(typeName, constSource, assignment, cause);
        if (transfer == nullptr)
        {
            refusal = CxxXvalueRefusal(typeName, constSource, assignment, cause);
            return false;
        }
        if (!EmitCxxStructorCall(typeName, *transfer, dest, { src })) return false;
        return ResetMovedStdFunctionSource(typeName, src);
}

std::string LLVMBackend::CxxXvalueRefusal(const std::string& typeName, bool constSource,
                                          bool assignment, const std::string& cause) const
{
        const std::string display = DisplayCxxClassName(typeName);
        return std::format("cannot {} C++ class '{}' from the rvalue reference '{}{}&&' this call "
                           "returns: {}", assignment ? "assign to" : "initialize", display,
                           constSource ? "const " : "", display, cause);
}

/*
 * The extractor recorded clang's verdict for `dst = src` per source kind (lvalue / rvalue, const
 * or not). Only when EVERY kind the source may be is refused does this fetch clang's own
 * diagnostic from a generated `*p0 = src;` wrapper; a wrapper clang accepts refuses nothing.
 */
bool LLVMBackend::CxxSameClassAssignmentRefused(const std::string& typeName, uint8_t kinds) const
{
        // A `[cpp]` struct's generated record is cflat's own; its assignment rules stay cflat's.
        if (kinds == 0 || IsCppStructName(typeName)) return false;
        auto record = cxxRecordEntries_.find(typeName);
        return record != cxxRecordEntries_.end()
            && (record->second.assignRefusedMask & kinds) == kinds;
}

LLVMBackend::CxxCopyCtorFault LLVMBackend::CxxTrivialCopyCtorRefusal(const std::string& typeName,
                                                                     bool constSource,
                                                                     bool rvalue) const
{
        // Nontrivial classes go through EmitCxxCopyOrMoveConstruct; a [cpp] struct keeps cflat's rules.
        const std::string resolved = ResolveTypeAlias(typeName);
        if (resolved.empty() || IsCppStructName(resolved) || !IsCxxTriviallyCopyableRecord(resolved))
            return CxxCopyCtorFault::None;
        auto record = cxxRecordEntries_.find(resolved);
        if (record == cxxRecordEntries_.end()) return CxxCopyCtorFault::None;
        const uint16_t bit = rvalue ? cflat_cinterop::CxxCopyCtorRefusedRvalue
            : constSource ? cflat_cinterop::CxxCopyCtorRefusedConstLvalue
                          : cflat_cinterop::CxxCopyCtorRefusedLvalue;
        const uint16_t mask = record->second.copyCtorRefusedMask;
        if ((mask & bit) == 0) return CxxCopyCtorFault::None;
        const bool movePick = rvalue && (mask & cflat_cinterop::CxxCopyCtorRvalueMovePick) != 0;
        const bool deleted = (mask & (bit << cflat_cinterop::CxxCopyCtorDeletedShift)) != 0;
        const bool isExplicit = (mask & (bit << cflat_cinterop::CxxCopyCtorExplicitShift)) != 0;
        if (movePick)
            return isExplicit ? CxxCopyCtorFault::MoveExplicit
                : deleted ? CxxCopyCtorFault::MoveDeleted : CxxCopyCtorFault::MoveInaccessible;
        return isExplicit ? CxxCopyCtorFault::CopyExplicit
            : deleted ? CxxCopyCtorFault::CopyDeleted : CxxCopyCtorFault::CopyInaccessible;
}

std::string LLVMBackend::CxxCopyInitRefusal(const std::string& typeName, bool constSource,
                                            bool rvalue, CxxCopyInitSite site,
                                            const std::string& name, const std::string& owner) const
{
        return CxxCopyInitRefusal(typeName, constSource, rvalue, site, name, DeferredText([&] { return owner; }));
}

std::string LLVMBackend::CxxCopyInitRefusal(const std::string& typeName, bool constSource,
                                            bool rvalue, CxxCopyInitSite site,
                                            const std::string& name, const DeferredText& owner) const
{
        using Fault = CxxCopyCtorFault;
        using Site = CxxCopyInitSite;
        const Fault fault = CxxTrivialCopyCtorRefusal(typeName, constSource, rvalue);
        // A selected deleted move constructor is refused by the move lowering itself.
        if (fault == Fault::MoveDeleted
            && (site == Site::Parameter || site == Site::Element || site == Site::Field))
            return {};
        if (fault != Fault::None)
        {
            const std::string shown = DisplayCxxClassName(typeName);
            const bool deleted = fault == Fault::CopyDeleted;
            const bool isExplicit = fault == Fault::CopyExplicit;
            // A by-value parameter names the remedy when the class still move-constructs.
            const bool moveRemedy = site == Site::Parameter
                && CxxTrivialCopyCtorRefusal(typeName, false, true) == Fault::None;
            switch (site)
            {
            case Site::Local:
                if (isExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into local '{}': its copy "
                        "constructor is explicit - construct the copy with '{}(x)' instead",
                        { shown, name, shown });
                break;
            case Site::Parameter:
                // `f(move x)` / a consumed last use: the caller's lvalue diagnostics never see it.
                if (fault == Fault::MoveInaccessible)
                    return LocalizeMessage("cannot move C++ class '{}' into parameter '{}' of '{}': its "
                        "move constructor is not accessible", { shown, name, owner });
                if (fault == Fault::MoveExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into parameter '{}' of '{}': its "
                        "move constructor is explicit", { shown, name, owner });
                if (rvalue && deleted)
                    return LocalizeMessage("cannot move C++ class '{}' into parameter '{}' of '{}': it has "
                        "no usable move constructor and its copy constructor is deleted", { shown, name, owner });
                if (rvalue && !isExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into parameter '{}' of '{}': it has "
                        "no usable move constructor and its copy constructor is not accessible",
                        { shown, name, owner });
                if (isExplicit && moveRemedy)
                    return LocalizeMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its "
                        "copy constructor is explicit - pass 'move x' or a temporary",
                        { shown, name, owner });
                if (isExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into parameter '{}' of '{}': its "
                        "copy constructor is explicit - pass a temporary", { shown, name, owner });
                break;
            case Site::ReturnSlot:
                if (isExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into the return slot: its copy "
                        "constructor is explicit", { shown });
                if (fault == Fault::MoveExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into the return slot: its move "
                        "constructor is explicit", { shown });
                break;
            case Site::Element:
                if (fault == Fault::MoveInaccessible)
                    return LocalizeMessage("cannot move C++ class '{}' into element {} of '{}': its move "
                        "constructor is not accessible", { shown, name, owner });
                if (fault == Fault::MoveExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into element {} of '{}': its move "
                        "constructor is explicit", { shown, name, owner });
                if (rvalue && deleted)
                    return LocalizeMessage("cannot move C++ class '{}' into element {} of '{}': it has no "
                        "usable move constructor and its copy constructor is deleted", { shown, name, owner });
                if (rvalue && !isExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into element {} of '{}': it has no "
                        "usable move constructor and its copy constructor is not accessible", { shown, name, owner });
                if (deleted)
                    return LocalizeMessage("cannot copy C++ class '{}' into element {} of '{}': its copy "
                        "constructor is deleted", { shown, name, owner });
                if (isExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into element {} of '{}': its copy "
                        "constructor is explicit", { shown, name, owner });
                return LocalizeMessage("cannot copy C++ class '{}' into element {} of '{}': its copy "
                    "constructor is not accessible", { shown, name, owner });
            case Site::Field:
                if (fault == Fault::MoveInaccessible)
                    return LocalizeMessage("cannot move C++ class '{}' into field '{}': its move "
                        "constructor is not accessible", { shown, name });
                if (fault == Fault::MoveExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into field '{}': its move "
                        "constructor is explicit", { shown, name });
                if (rvalue && deleted)
                    return LocalizeMessage("cannot move C++ class '{}' into field '{}': it has no usable move "
                        "constructor and its copy constructor is deleted", { shown, name });
                if (rvalue && !isExplicit)
                    return LocalizeMessage("cannot move C++ class '{}' into field '{}': it has no usable move "
                        "constructor and its copy constructor is not accessible", { shown, name });
                if (deleted)
                    return LocalizeMessage("cannot copy C++ class '{}' into field '{}': its copy "
                        "constructor is deleted", { shown, name });
                if (isExplicit)
                    return LocalizeMessage("cannot copy C++ class '{}' into field '{}': its copy "
                        "constructor is explicit", { shown, name });
                return LocalizeMessage("cannot copy C++ class '{}' into field '{}': its copy "
                    "constructor is not accessible", { shown, name });
            }
            return {};
        }
        // A CFlat struct copies member-wise; a move (`move x`, `return local;`) moves its fields.
        std::string fieldPath, fieldType;
        Fault fieldFault = Fault::None;
        if (rvalue ? !FindUnmovableCxxStruct(typeName, fieldPath, fieldType, fieldFault)
                   : !FindUncopyableCxxField(typeName, constSource, fieldPath, fieldType, fieldFault))
            return {};
        const std::string shown = SpellDiagnosticType(*this, TypeAndValue{ .TypeName = typeName });
        const std::string fieldShown = DisplayCxxClassName(fieldType);
        const bool deleted = fieldFault == Fault::CopyDeleted;
        if (rvalue)
            switch (site)
            {
            case Site::Local:
                return deleted
                    ? LocalizeMessage("cannot move struct '{}' into local '{}': it has no usable move "
                          "constructor, and field '{}' of C++ class '{}' has a deleted copy constructor",
                          { shown, name, fieldPath, fieldShown })
                    : LocalizeMessage("cannot move struct '{}' into local '{}': it has no usable move "
                          "constructor, and field '{}' of C++ class '{}' has an inaccessible copy "
                          "constructor", { shown, name, fieldPath, fieldShown });
            case Site::Parameter:
                return deleted
                    ? LocalizeMessage("cannot move struct '{}' into parameter '{}' of '{}': it has no "
                          "usable move constructor, and field '{}' of C++ class '{}' has a deleted copy "
                          "constructor", { shown, name, owner, fieldPath, fieldShown })
                    : LocalizeMessage("cannot move struct '{}' into parameter '{}' of '{}': it has no "
                          "usable move constructor, and field '{}' of C++ class '{}' has an inaccessible "
                          "copy constructor", { shown, name, owner, fieldPath, fieldShown });
            case Site::ReturnSlot:
                return deleted
                    ? LocalizeMessage("cannot move struct '{}' into the return slot: it has no usable "
                          "move constructor, and field '{}' of C++ class '{}' has a deleted copy "
                          "constructor", { shown, fieldPath, fieldShown })
                    : LocalizeMessage("cannot move struct '{}' into the return slot: it has no usable "
                          "move constructor, and field '{}' of C++ class '{}' has an inaccessible copy "
                          "constructor", { shown, fieldPath, fieldShown });
            case Site::Element:
                return deleted
                    ? LocalizeMessage("cannot move struct '{}' into element {} of '{}': it has no usable "
                          "move constructor, and field '{}' of C++ class '{}' has a deleted copy "
                          "constructor", { shown, name, owner, fieldPath, fieldShown })
                    : LocalizeMessage("cannot move struct '{}' into element {} of '{}': it has no usable "
                          "move constructor, and field '{}' of C++ class '{}' has an inaccessible copy "
                          "constructor", { shown, name, owner, fieldPath, fieldShown });
            case Site::Field:
                return deleted
                    ? LocalizeMessage("cannot move struct '{}' into field '{}': it has no usable move "
                          "constructor, and field '{}' of C++ class '{}' has a deleted copy constructor",
                          { shown, name, fieldPath, fieldShown })
                    : LocalizeMessage("cannot move struct '{}' into field '{}': it has no usable move "
                          "constructor, and field '{}' of C++ class '{}' has an inaccessible copy "
                          "constructor", { shown, name, fieldPath, fieldShown });
            }
        switch (site)
        {
        case Site::Local:
            return deleted
                ? LocalizeMessage("cannot copy struct '{}' into local '{}': field '{}' of C++ class '{}' "
                      "has a deleted copy constructor", { shown, name, fieldPath, fieldShown })
                : LocalizeMessage("cannot copy struct '{}' into local '{}': field '{}' of C++ class '{}' "
                      "has an inaccessible copy constructor", { shown, name, fieldPath, fieldShown });
        case Site::Parameter:
            return deleted
                ? LocalizeMessage("cannot copy struct '{}' into parameter '{}' of '{}': field '{}' of C++ "
                      "class '{}' has a deleted copy constructor",
                      { shown, name, owner, fieldPath, fieldShown })
                : LocalizeMessage("cannot copy struct '{}' into parameter '{}' of '{}': field '{}' of C++ "
                      "class '{}' has an inaccessible copy constructor",
                      { shown, name, owner, fieldPath, fieldShown });
        case Site::ReturnSlot:
            return deleted
                ? LocalizeMessage("cannot copy struct '{}' into the return slot: field '{}' of C++ class "
                      "'{}' has a deleted copy constructor", { shown, fieldPath, fieldShown })
                : LocalizeMessage("cannot copy struct '{}' into the return slot: field '{}' of C++ class "
                      "'{}' has an inaccessible copy constructor", { shown, fieldPath, fieldShown });
        case Site::Element:
            return deleted
                ? LocalizeMessage("cannot copy struct '{}' into element {} of '{}': field '{}' of C++ "
                      "class '{}' has a deleted copy constructor",
                      { shown, name, owner, fieldPath, fieldShown })
                : LocalizeMessage("cannot copy struct '{}' into element {} of '{}': field '{}' of C++ "
                      "class '{}' has an inaccessible copy constructor",
                      { shown, name, owner, fieldPath, fieldShown });
        case Site::Field:
            return deleted
                ? LocalizeMessage("cannot copy struct '{}' into field '{}': field '{}' of C++ class '{}' "
                      "has a deleted copy constructor", { shown, name, fieldPath, fieldShown })
                : LocalizeMessage("cannot copy struct '{}' into field '{}': field '{}' of C++ class '{}' "
                      "has an inaccessible copy constructor", { shown, name, fieldPath, fieldShown });
        }
        return {};
}

bool LLVMBackend::FindUncopyableCxxField(const std::string& typeName, bool constSource,
                                         std::string& fieldPath, std::string& fieldType,
                                         CxxCopyCtorFault& fault) const
{
        if (cxxRecordEntries_.empty()) return false;
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&, const std::string&)> walk =
            [&](const std::string& name, const std::string& prefix) {
            if (!seen.insert(name).second || IsCxxRecord(name) || IsCppStructName(name)) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            // A user `copy` replaces the member-wise copy (the synthesized one is member-wise).
            if (auto copies = functionTable.find("copy"); copies != functionTable.end())
                for (const auto& sym : copies->second)
                    if (!sym.Parameters.empty() && sym.Parameters[0].TypeName == name
                        && sym.UniqueName != name + ".copy.synth")
                        return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias
                    || field.IsSimd || field.IsBitfield || field.IsPadding)
                    continue;
                const std::string fieldName = ResolveTypeAlias(field.TypeName);
                const std::string path = prefix + field.VariableName;
                if (IsCxxRecord(fieldName))
                {
                    // The member copy is a direct-init: an explicit copy constructor serves it.
                    const CxxCopyCtorFault found = CxxTrivialCopyCtorRefusal(fieldName, constSource, false);
                    if (found == CxxCopyCtorFault::None || found == CxxCopyCtorFault::CopyExplicit)
                        continue;
                    fieldPath = path;
                    fieldType = fieldName;
                    fault = found;
                    return true;
                }
                if (walk(fieldName, path + ".")) return true;
            }
            return false;
        };
        return walk(ResolveTypeAlias(typeName), "");
}

bool LLVMBackend::FindUnmovableCxxStruct(const std::string& typeName, std::string& fieldPath,
                                         std::string& fieldType, CxxCopyCtorFault& fault) const
{
        if (cxxRecordEntries_.empty()) return false;
        // The member-wise move is a direct-init per field: an explicit constructor serves it.
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&)> moveRefused = [&](const std::string& name) {
            if (!seen.insert(name).second || IsCxxRecord(name) || IsCppStructName(name)) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias
                    || field.IsSimd || field.IsBitfield || field.IsPadding)
                    continue;
                const std::string fieldName = ResolveTypeAlias(field.TypeName);
                if (!IsCxxRecord(fieldName))
                {
                    std::string innerPath, innerType;
                    CxxCopyCtorFault innerFault = CxxCopyCtorFault::None;
                    if (dataStructures.contains(fieldName)
                        && FindUncopyableCxxField(fieldName, true, innerPath, innerType, innerFault)
                        && moveRefused(fieldName))
                        return true;
                    continue;
                }
                const CxxCopyCtorFault found = CxxTrivialCopyCtorRefusal(fieldName, false, true);
                if (found != CxxCopyCtorFault::None && found != CxxCopyCtorFault::CopyExplicit
                    && found != CxxCopyCtorFault::MoveExplicit)
                    return true;
            }
            return false;
        };
        const std::string resolved = ResolveTypeAlias(typeName);
        return FindUncopyableCxxField(resolved, true, fieldPath, fieldType, fault) && moveRefused(resolved);
}

bool LLVMBackend::RefuseCxxFieldByteCopy(const std::string& typeName)
{
        if (!HasCxxRecords()) return false;
        std::string fieldPath, fieldType;
        CxxCopyCtorFault fault = CxxCopyCtorFault::None;
        if (!FindUncopyableCxxField(typeName, false, fieldPath, fieldType, fault)) return false;
        const std::string why = LocalizeMessage(
            "cannot copy struct '{}' because field '{}' contains C++ class '{}' whose "
            "copy constructor is {}",
            { SpellDiagnosticType(*this, TypeAndValue{ .TypeName = typeName }), fieldPath,
              DisplayCxxClassName(fieldType),
              fault == CxxCopyCtorFault::CopyDeleted ? "deleted" : "not accessible from the imported header" });
        // Generic methods are instantiated eagerly; fire only if this one is called, like compile_error.
        const auto& origin = gts.activeInstantiationOrigin;
        auto* block = builder->GetInsertBlock();
        if (origin.valid && block != nullptr && block->getParent() != nullptr
            && (gts.genericStructTemplates.count(origin.templateName) != 0
                || gts.genericClassTemplates.count(origin.templateName) != 0))
        {
            poisonedFunctions.emplace(block->getParent()->getName().str(), why);
            return false;
        }
        LogError(why);
        return true;
}

bool LLVMBackend::HasUncopyableCxxField(const std::string& typeName) const
{
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&)> walk = [&](const std::string& name) {
            if (!seen.insert(name).second || IsCxxRecord(name) || IsCppStructName(name)) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end() || HasRealCopyOverloadFor(name)) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias
                    || field.IsSimd || field.IsBitfield || field.IsPadding)
                    continue;
                const std::string fieldName = ResolveTypeAlias(field.TypeName);
                if (IsForeignNontrivialCxxClass(fieldName))
                {
                    if (!IsCopyableType(fieldName)) return true;
                    continue;
                }
                if (walk(fieldName)) return true;
            }
            return false;
        };
        return walk(ResolveTypeAlias(typeName));
}

bool LLVMBackend::FindUnassignableCxxField(const std::string& typeName, uint8_t kinds,
                                           std::string& fieldPath, std::string& fieldType) const
{
        std::unordered_set<std::string> seen;
        std::function<bool(const std::string&, const std::string&)> walk =
            [&](const std::string& name, const std::string& prefix) {
            if (!seen.insert(name).second) return false;
            auto it = dataStructures.find(name);
            if (it == dataStructures.end()) return false;
            // A user destructor or `unique` field rebuilds the struct in place instead of assigning
            // its fields (EmitLoweredMemberwiseAssign), so no field operator= runs.
            if (it->second.Destructor != nullptr) return false;
            for (const auto& field : it->second.StructFields)
                if (field.IsUnique && !field.IsAlias) return false;
            for (const auto& field : it->second.StructFields)
            {
                if (field.Pointer || field.ElemPointer || field.IsArrayView || field.IsAlias
                    || field.IsSimd || field.IsBitfield || field.IsPadding)
                    continue;
                const std::string fieldName = ResolveTypeAlias(field.TypeName);
                const std::string path = prefix + field.VariableName;
                if (IsCxxRecord(fieldName))
                {
                    if (!CxxSameClassAssignmentRefused(fieldName, kinds)) continue;
                    fieldPath = path;
                    fieldType = fieldName;
                    return true;
                }
                if (walk(fieldName, path + ".")) return true;
            }
            return false;
        };
        return !IsCxxRecord(typeName) && walk(typeName, "");
}

std::string LLVMBackend::CxxSameClassAssignmentRefusal(const std::string& typeName, uint8_t kinds,
                                                       bool rvalueReceiver)
{
        // The lvalue-receiver mask says nothing about a prvalue receiver: probe clang for it.
        if (!rvalueReceiver && !CxxSameClassAssignmentRefused(typeName, kinds)) return {};
        // Clang deletes the implicit copy assignment because of a reference member: cflat's own
        // wording names the class and the first reference member (the reference is a pointer slot).
        const auto record = cxxRecordEntries_.find(typeName);
        if (record != cxxRecordEntries_.end()
            && (record->second.assignRefusedMask & cflat_cinterop::CxxAssignRefusedReferenceMember) != 0)
        {
            std::string member;
            if (auto it = dataStructures.find(ResolveTypeAlias(typeName)); it != dataStructures.end())
                for (const auto& field : it->second.StructFields)
                    if (member.empty() && field.IsAlias && field.Pointer) member = field.VariableName;
            return std::format("cannot assign '{}': its copy assignment is deleted because member '{}' "
                "is a reference; construct a new object instead", DisplayCxxClassName(typeName), member);
        }
        const uint8_t kind = kinds & static_cast<uint8_t>(-kinds);
        const std::string key = typeName + "|" + std::to_string(kind) + (rvalueReceiver ? "|rv" : "");
        if (auto known = cxxAssignRefusals_.find(key); known != cxxAssignRefusals_.end())
            return known->second;
        std::string& refusal = cxxAssignRefusals_[key];
        std::string ownerSpelling;
        auto groupIt = cxxTypeOwnerGroup_.find(typeName);
        if (groupIt == cxxTypeOwnerGroup_.end() || !CxxSpellingForCflatType(typeName, ownerSpelling))
        {
            // An unnamed member type has no spelling to ask clang with: the recorded verdict decides.
            if (typeName.find("__anon") != std::string::npos && CxxSameClassAssignmentRefused(typeName, kinds))
                refusal = std::format("cannot assign '{}': C++ deletes its assignment (a const or "
                    "non-copyable member); assign its fields instead", DisplayCxxClassName(typeName));
            return refusal;
        }
        CxxRequestGroup group = MakeCxxClassRequestGroup(groupIt->second, typeName);
        if (group.headers.empty()) return refusal;
        const bool constSource = (kind & (cflat_cinterop::CxxAssignRefusedConstLvalue
                                          | cflat_cinterop::CxxAssignRefusedConstRvalue)) != 0;
        const bool lvalue = (kind & (cflat_cinterop::CxxAssignRefusedLvalue
                                     | cflat_cinterop::CxxAssignRefusedConstLvalue)) != 0;
        const std::string source = (constSource ? "const " : "") + ownerSpelling;
        const std::string wrapperName = std::format("__cflat_assign_refusal_{:016x}",
            HashWrapperKey(typeName + "|assign-refusal-" + std::to_string(kind)
                + (rvalueReceiver ? "|rv" : "") + "|" + ownerSpelling));
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) void " + wrapperName
            + "(" + ownerSpelling + " * p0, " + source + " * p1) { "
            + (rvalueReceiver ? "static_cast<" + ownerSpelling + " &&>(*p0)" : std::string("*p0")) + " = "
            + (lvalue ? std::string("*p1") : "static_cast<" + source + " &&>(*p1)") + "; }\n";
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry signature;
        std::string error;
        if (RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "ASSIGN_REFUSAL",
                                       signature, error))
            return refusal;
        std::string cause = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
        if (cause.empty()) cause = FirstCxxErrorLine(error);
        if (cause.empty()) return refusal;
        refusal = cause.starts_with("clang: ") ? cause : "clang: " + cause;
        return refusal;
}

/*
 * Members cflat's direct pick cannot rank against, so clang must select even when the class is
 * trivially copyable (where cflat otherwise byte-copies, which IS the trivial copy / move): a
 * constructor / assignment template (it can win on the exact `T&&` binding), an `explicit` move
 * constructor (copy-initialization skips it), a deleted move constructor, a const-qualified
 * assignment (a non-const competitor can win).
 */
bool LLVMBackend::CxxCopyAssignImplicitlyDeleted(const std::string& typeName) const
{
        const CxxClassInfo* info = GetCxxClassInfoWithConstructors(typeName);
        return info != nullptr && info->hasDeletedMoveCtor && !info->hasMoveAssign
            && !info->hasCopyAssign;
}

bool LLVMBackend::CxxTrivialMoveNeedsTransfer(const std::string& typeName, bool constSource,
                                              bool assignment)
{
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        if (info == nullptr || !cxxTypeOwnerGroup_.contains(typeName) || IsCppStructName(typeName))
            return false;
        if (assignment)
        {
            if (info->hasAssignTemplate) return true;
            if (CxxCopyAssignImplicitlyDeleted(typeName)) return true;
            for (const auto* list : { &info->moveAssignOverloads, &info->copyAssignOverloads })
                for (const auto& m : *list)
                    if (m.isConstReceiver) return true;
            return false;
        }
        info = GetCxxClassInfoWithConstructors(typeName);
        if (info->hasCtorTemplate || (!constSource && info->hasDeletedMoveCtor)) return true;
        for (const auto& c : info->constructors)
            if (c.isMoveCtor && !constSource && c.isExplicit) return true;
        return false;
}

/*
 * RULING 2026-10-01: CFlat `move x` of a C++ class object is `static_cast<[const] T&&>(x)`, the
 * member clang selects for `std::move(x)`. The direct member cflat already binds is that pick
 * for a non-const source with a bound move constructor / move assignment; anything else (const
 * source, implicit, deleted or absent move) goes through the clang-selected xvalue transfer, so
 * a deleted move is refused instead of silently copying.
 */
bool LLVMBackend::CxxExplicitMoveNeedsTransfer(const std::string& typeName, bool constSource,
                                               bool assignment)
{
        if (CxxTrivialMoveNeedsTransfer(typeName, constSource, assignment)) return true;
        const CxxClassInfo* info = GetCxxClassInfo(typeName);
        // A CFlat `[cpp]` struct keeps its own move rules and diagnostics.
        if (info == nullptr || !cxxTypeOwnerGroup_.contains(typeName) || IsCppStructName(typeName))
            return false;
        if (constSource) return true;
        // Exactly one bound `T&&` member is clang's pick; several (`T&&` beside `const T&&`) or
        // none leave the choice to clang.
        auto soleMutable = [](const auto& members) {
            int count = 0;
            bool constRef = false;
            for (const auto* m : members)
            {
                ++count;
                constRef = m->params.size() == 2 && m->params[1].CxxConstRef();
            }
            return count == 1 && !constRef;
        };
        std::vector<const CxxClassInfo::Structor*> members;
        if (assignment)
        {
            if (!info->hasMoveAssign) return true;
            for (const auto& m : info->moveAssignOverloads) members.push_back(&m);
            if (members.empty()) members.push_back(&info->moveAssign);
            return !soleMutable(members);
        }
        if (FindCxxMoveCtor(typeName) == nullptr) return true;
        for (const auto& c : info->constructors)
            if (c.isMoveCtor) members.push_back(&c);
        return !soleMutable(members);
}

bool LLVMBackend::EmitCxxExplicitMoveTransfer(const std::string& typeName, llvm::Value* dest,
                                              llvm::Value* src, bool constSource, bool assignment,
                                              const std::string& sourceName, std::string& refusal)
{
        std::string cause;
        const CxxClassInfo::Structor* transfer
            = RequestCxxXvalueTransfer(typeName, constSource, assignment, cause);
        if (transfer == nullptr)
        {
            refusal = std::format("cannot {} C++ class '{}' from 'move {}' (std::move of a{} '{}'): {}",
                                  assignment ? "move-assign" : "move-construct",
                                  DisplayCxxClassName(typeName), sourceName,
                                  constSource ? " const" : "", DisplayCxxClassName(typeName), cause);
            return false;
        }
        if (!EmitCxxStructorCall(typeName, *transfer, dest, { src })) return false;
        return ResetMovedStdFunctionSource(typeName, src, sourceName);
}

/*
 * `move x` of a TRIVIALLY COPYABLE C++ class reaching a sink that byte-copies it (an `auto`
 * local, a register return, a by-value argument): when clang's pick for the xvalue is not the
 * trivial move (CxxTrivialMoveNeedsTransfer), construct a temporary through that pick and let
 * the sink byte-copy the temporary, which is the elided C++ result. `nv` then names the
 * temporary. The caller has established that the source is `move x`. False when nothing
 * applies; a refusal is logged by the caller.
 */
bool LLVMBackend::MaterializeTrivialCxxExplicitMove(NamedVariable& nv,
                                                    const std::string& sourceName,
                                                    std::string& refusal)
{
        const std::string& typeName = nv.TypeAndValue.TypeName;
        if (nv.Storage == nullptr || nv.TypeAndValue.Pointer || nv.TypeAndValue.IsArrayView
            || IsForeignNontrivialCxxClass(typeName) || IsCxxRvalueRefClassResult(nv))
            return false;
        const bool constSource = CxxConstReceiverKind(nv) != 0;
        if (!CxxTrivialMoveNeedsTransfer(typeName, constSource, false)) return false;
        llvm::Type* recordType = GetType(TypeAndValue{ .TypeName = typeName });
        if (recordType == nullptr || !recordType->isSized()) return false;
        auto* temp = AllocaAtEntry(recordType, nullptr, "cxx.movetemp",
                                   module->getDataLayout().getABITypeAlign(recordType).value());
        if (!EmitCxxExplicitMoveTransfer(typeName, temp, nv.Storage, constSource, false,
                                         sourceName, refusal))
            return false;
        nv.Storage = temp;
        nv.Primary = builder->CreateLoad(recordType, temp);
        nv.IsCxxMoveSelected = true;
        return true;
}

// A call argument naming a function directly (not a pointer variable or call result).
bool LLVMBackend::IsCxxFunctionDesignatorArgument(const NamedVariable& arg) const
{
        return arg.Primary != nullptr
            && llvm::isa<llvm::Function>(arg.Primary->stripPointerCasts());
}

// A value-producing call whose C++ result is a function reference: Primary is the code address.
bool LLVMBackend::IsCxxFunctionCallResultArgument(const NamedVariable& arg) const
{
        const llvm::CallBase* call = llvm::dyn_cast_or_null<llvm::CallBase>(arg.Primary);
        if (call == nullptr)
            if (const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary))
                call = llvm::dyn_cast<llvm::CallBase>(load->getPointerOperand());
        if (call == nullptr) return false;
        // The callee's declared return decides: a C++ `R (&)(A)` return (a pointer-typed function
        // value marked as a reference), never a CFlat function<> or a `R (*)(A)` return.
        const auto* callee = call->getCalledFunction();
        const FunctionSymbol* symbol = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
        // A reference to a function POINTER (`R (*&)(A)`) is no function reference.
        return symbol != nullptr && symbol->IsCxx && symbol->ReturnType.IsFunctionPointer
            && !symbol->ReturnType.IsCxxRefToPointer
            && (symbol->ReturnType.IsAlias || symbol->ReturnType.IsCxxRef());
}

// (a) a function name, (b) a stored C++ function reference (an alias or an imported global, never a
// CFlat local slot), (c) a C++ call returning a function reference.
bool LLVMBackend::IsCxxFunctionReferenceArgument(const NamedVariable& arg) const
{
        if (IsCxxFunctionDesignatorArgument(arg) || IsCxxFunctionCallResultArgument(arg))
            return true;
        if (arg.IsCxxFunctionReferenceValue)
            return true;
        if (arg.Storage == nullptr)
            return false;
        // A reference to a function POINTER is no function reference (FNREFCTOR).
        if ((arg.TypeAndValue.IsAlias || arg.TypeAndValue.IsCxxRef()) && !arg.TypeAndValue.IsCxxRefToPointer)
            return true;
        return IsCxxFunctionReferenceGlobalLoad(arg, false);
}

// A C++ function-reference lvalue read (reference global, static or member): its Storage is the referent's
// code address (APGARF), never a pointer slot. A CFlat alias or a `R (*&)(A)` is no such lvalue.
bool LLVMBackend::IsCxxFunctionReferenceLvalue(const NamedVariable& arg) const
{
        if (arg.Storage == nullptr || !arg.TypeAndValue.IsFunctionPointer || arg.TypeAndValue.Pointer
            || arg.TypeAndValue.IsCxxRefToPointer)
            return false;
        return arg.Storage == arg.Primary || IsCxxFunctionReferenceGlobalLoad(arg, false);
}

bool LLVMBackend::IsCxxDeclaredFunctionDesignator(const NamedVariable& arg) const
{
        if (!IsCxxFunctionDesignatorArgument(arg))
            return false;
        const FunctionSymbol* symbol = FindSymbolForFunction(
            llvm::cast<llvm::Function>(arg.Primary->stripPointerCasts()));
        return symbol != nullptr && symbol->IsCxx;
}

// A function pointer read from C++ storage: an imported global, a member of a C++ class, or a C++
// call result, also through a C++ `R (*&)(A)` reference load. CFlat slots are not.
bool LLVMBackend::IsCxxFunctionPointerStorage(const NamedVariable& arg) const
{
        if (!arg.FieldName.empty() && !arg.OwningStructName.empty()
            && IsCxxRecord(arg.OwningStructName))
            return true;
        const llvm::Value* at = arg.Storage;
        for (int hops = 0; at != nullptr && hops < 16; hops++)
        {
            at = at->stripPointerCasts();
            if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(at))
                return cxxHeaderGlobalSymbols_.count(global->getName().str()) != 0;
            if (const auto* call = llvm::dyn_cast<llvm::CallBase>(at))
            {
                const llvm::Function* callee = call->getCalledFunction();
                const FunctionSymbol* symbol = callee != nullptr ? FindSymbolForFunction(callee) : nullptr;
                return symbol != nullptr && symbol->IsCxx;
            }
            if (const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(at))
            {
                const auto* record = llvm::dyn_cast<llvm::StructType>(slot->getAllocatedType());
                return record != nullptr && record->hasName() && IsCxxRecord(record->getName().str());
            }
            if (const auto* gep = llvm::dyn_cast<llvm::GEPOperator>(at))
            {
                if (const auto* instruction = llvm::dyn_cast<llvm::Instruction>(gep))
                    if (const llvm::MDNode* field = instruction->getMetadata("cflat.cxx.field");
                        field != nullptr && field->getNumOperands() == 2)
                        if (const auto* owner = llvm::dyn_cast<llvm::MDString>(field->getOperand(0));
                            owner != nullptr && IsCxxRecord(owner->getString().str()))
                            return true;
                const auto* record = llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
                if (record != nullptr && record->hasName() && IsCxxRecord(record->getName().str()))
                    return true;
                at = gep->getPointerOperand();
            }
            else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(at))
                at = load->getPointerOperand();
            else
                return false;
        }
        return false;
}

// A C++ reference global binds a function: Storage is the load of a pointer global with a C++ (_Z) name
// whose initializer, if any, is that function. A CFlat function<> global has no _Z name. wholeGlobal: the
// global itself is the reference, so Storage IS the code address. Otherwise a member of a C++ class global
// at a constant offset also counts when that member is declared `R (&)(A)` / `R (&&)(A)`.
bool LLVMBackend::IsCxxFunctionReferenceGlobalLoad(const NamedVariable& arg, bool wholeGlobal) const
{
        if (arg.Storage == nullptr)
            return false;
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(arg.Storage->stripPointerCasts());
        if (load == nullptr || !load->getType()->isPointerTy())
            return false;
        const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()->stripPointerCasts());
        if (global != nullptr && global->getValueType()->isPointerTy())
        {
            // Itanium `_Z` or MSVC `?` mangling: a C++ global, never a CFlat one.
            if ((!global->getName().starts_with("_Z") && !global->getName().starts_with("?"))
                || cxxRefToPointerGlobalSymbols_.count(global->getName().str()) != 0)
                return false;
            return !global->hasInitializer()
                || llvm::isa<llvm::Function>(global->getInitializer()->stripPointerCasts());
        }
        if (wholeGlobal || module == nullptr)
            return false;
        // A member: only constant GEPs are folded into the offset; a variable index leaves a non-global base.
        const llvm::DataLayout& layout = module->getDataLayout();
        llvm::APInt offset(layout.getIndexTypeSizeInBits(load->getPointerOperand()->getType()), 0);
        global = llvm::dyn_cast<llvm::GlobalVariable>(load->getPointerOperand()->stripAndAccumulateConstantOffsets(
            layout, offset, true));
        if (global == nullptr || (!global->getName().starts_with("_Z") && !global->getName().starts_with("?"))
            || offset.isNegative())
            return false;
        // Walk down to the leaf: peel arrays, then descend into the member subobject holding the offset. Only a field
        // declared `R (&)(A)` / `R (&&)(A)` exactly at the remaining offset of its own record is a function reference.
        uint64_t remaining = offset.getZExtValue();
        llvm::Type* type = global->getValueType();
        for (int depth = 0; depth < 32; ++depth)
        {
            if (auto* array = llvm::dyn_cast<llvm::ArrayType>(type))
            {
                const uint64_t elementSize = layout.getTypeAllocSize(array->getElementType()).getFixedValue();
                if (elementSize == 0 || remaining >= elementSize * array->getNumElements()) return false;
                remaining %= elementSize;
                type = array->getElementType();
                continue;
            }
            auto* structType = llvm::dyn_cast<llvm::StructType>(type);
            if (structType == nullptr || structType->isOpaque() || !structType->hasName()) return false;
            // Every level must be a known C++ record; a union's members overlap, so its layout names no member.
            auto record = cxxRecordEntries_.find(ResolveTypeAlias(structType->getName().str()));
            if (record == cxxRecordEntries_.end() || record->second.isUnion) return false;
            for (const CRecordFieldEntry& field : record->second.fields)
                if (!field.isBitfield && !field.isZeroSize && field.offsetBytes == remaining
                    && CxxBraceFieldIsFunctionReference(field.ctype))
                    return true;
            const llvm::StructLayout* structLayout = layout.getStructLayout(structType);
            if (remaining >= structLayout->getSizeInBytes()) return false;
            const unsigned element = structLayout->getElementContainingOffset(remaining);
            remaining -= structLayout->getElementOffset(element).getFixedValue();
            type = structType->getElementType(element);
        }
        return false;
}

// A function-pointer reference and its cv forms: the referent `R (*)(A)` as clang canonicalizes it.

// The C++ type inside a `__typeof__( ... )` spelling (CxxThinFunctionPointerSpelling's form).

std::string LLVMBackend::CxxConstructorRvalueRefBindRefusal(
        const std::string& typeName, const std::vector<NamedVariable>& arguments) const
{
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return {};
        // A constructor template may deduce `F&&` as `F&` for the lvalue: overload resolution decides.
        if (record->second.hasCtorTemplate || !record->second.ctorTemplates.empty()) return {};
        for (size_t index = 0; index < arguments.size(); ++index)
        {
            const NamedVariable& argument = arguments[index];
            if (IsCxxRvalueReferenceArgument(argument)) continue;
            TypeAndValue functionType = argument.TypeAndValue;
            if (IsCxxFunctionDesignatorArgument(argument))
                if (auto* function = llvm::dyn_cast<llvm::Function>(
                        argument.Primary->stripPointerCasts()))
                    if (const FunctionSymbol* symbol = FindSymbolForFunction(function))
                        functionType = FuncPtrSigOfSymbol(*symbol);
            if (functionType.TypeName.empty() && !functionType.Rare.get().FuncPtrReturnTypeName.empty())
                functionType.TypeName = "__c_fn_ptr";
            std::string spelling;
            if (!CxxThinFunctionPointerSpelling(functionType, spelling)) continue;
            spelling = CxxTypeofInner(spelling);
            if (spelling.empty()) continue;
            bool hasExactNonRvalueParameter = false;
            bool hasExactRvalueReference = false;
            std::string parameterName = "argument";
            for (const auto& member : Pin(record->second.members))
            {
                if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                    || index + 1 >= member.paramTypes.size())
                    continue;
                bool arityFits = member.paramTypes.size() >= arguments.size() + 1;
                for (size_t n = arguments.size() + 1; arityFits && n < member.paramTypes.size(); ++n)
                    if ((n >= member.defaultArgs.size() || member.defaultArgs[n].kind.empty())
                        && !(n + 1 == member.paramTypes.size()
                            && member.paramTypes[n].ends_with("...")))
                        arityFits = false;
                if (!arityFits) continue;
                // Any other parameter type (by-value Fn, bool, ...) may still take the lvalue.
                if (member.paramTypes[index + 1].find("&&") == std::string::npos)
                {
                    hasExactNonRvalueParameter = true;
                    continue;
                }
                const std::string referent = CxxFunctionPointerReferentParameter(
                    member.paramTypes[index + 1]);
                if (referent.empty() || SqueezeCxxSpelling(referent)
                    != SqueezeCxxSpelling(spelling))
                    continue;
                if (member.paramTypes[index + 1].find("&&") != std::string::npos)
                {
                    hasExactRvalueReference = true;
                    if (index + 1 < member.paramNames.size()
                        && !member.paramNames[index + 1].empty())
                        parameterName = member.paramNames[index + 1];
                }
                else
                    hasExactNonRvalueParameter = true;
            }
            if (hasExactRvalueReference && !hasExactNonRvalueParameter)
                return std::format(
                    "parameter '{}' of '{}' is an rvalue reference; pass 'move <arg>' "
                    "or a temporary", parameterName,
                    SpellType(*this, TypeAndValue{ .TypeName = typeName }));
        }
        return {};
}

// `X *const &`: a C++ const reference to a pointer (a literal binds its decayed temporary).

/*
 * A string literal is an lvalue `const char[N]` with static storage. The wrapper takes its address
 * as `const char *` and rebuilds that array lvalue, so C++ deduces `T&&` / `const T&` as
 * `const char(&)[N]` (a forwarded reference refers to the literal itself, never a wrapper slot),
 * prefers an array-reference overload, and refuses a `const char *&` as clang does. Empty when
 * the argument is not a literal.
 */
std::string LLVMBackend::CxxStringLiteralArrayLvalue(const NamedVariable& arg,
                                                     size_t parameterIndex) const
{
        auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
        if (constant == nullptr) return {};
        auto length = stringLiteralLenByPtr.find(constant);
        if (length == stringLiteralLenByPtr.end()) return {};
        const char* elementType = arg.TypeAndValue.TypeName == "c8" ? "char8_t" : "char";
        return std::format("(*reinterpret_cast<const {} (*)[{}]>(p{}))", elementType,
                           length->second + 1, parameterIndex);
}

/*
 * A string literal crossed as its own array lvalue (literalParams: wrapper parameter indices) and
 * the callee clang selected binds `X *const &` to its DECAYED pointer (RawSig::paramTemporaryTypes
 * from WrapperLiteralPointerTemporaries): that temporary dies with the wrapper frame. Re-spell
 * those formals `X *const &` and pass them straight through, so the CFlat caller owns the slot
 * until its full-expression ends (cxx.refptr.arg), and require the re-spelled wrapper to select
 * the SAME callee. True with nothing to do or after a re-spelling (bound, calls, wrapperName
 * updated); false with `error` when clang refuses the re-spelled call or selects another callee.
 */
bool LLVMBackend::RetargetCxxLiteralPointerTemporaries(
        CSigEntry& bound, const std::vector<size_t>& literalParams,
        std::vector<std::string>& parameterSpellings, std::vector<std::string>& calls,
        const std::function<std::string(const std::vector<std::string>&, std::string&)>& makeInput,
        const std::function<bool(const std::string&, const std::string&, CSigEntry&,
                                 std::string&)>& request,
        const std::string& displayName, std::string& wrapperName, std::string& error)
{
        std::vector<std::pair<size_t, std::string>> plan;
        for (size_t k : literalParams)
            if (k < bound.paramTemporarySpellings.size() && k < parameterSpellings.size()
                && k < calls.size() && bound.paramTemporarySpellings[k].ends_with("*"))
                plan.emplace_back(k, bound.paramTemporarySpellings[k]);
        if (plan.empty()) return true;
        const std::vector<std::string> sourceSpellings = parameterSpellings;
        std::vector<std::string> retargetCalls;
        std::string name;
        CSigEntry retargeted;
        bool sameCallee = false;
        // The caller's slot as `X *const &`; an `X *&&` callee takes it as an xvalue `X *&&` instead.
        for (const bool xvalue : { false, true })
        {
            retargetCalls = calls;
            for (const auto& [k, type] : plan)
            {
                const std::string slot = "p" + std::to_string(k);
                parameterSpellings[k] = type + (xvalue ? "&&" : "const &");
                retargetCalls[k] = xvalue ? "static_cast<" + type + "&&>(" + slot + ")" : slot;
            }
            const std::string input = makeInput(retargetCalls, name);
            parameterSpellings = sourceSpellings;
            std::string requestError;
            retargeted = CSigEntry{};
            sameCallee = request(name, input, retargeted, requestError)
                && !bound.calleeIdentity.empty() && retargeted.calleeIdentity == bound.calleeIdentity;
            if (sameCallee) break;
        }
        if (!sameCallee)
        {
            error = std::format("C++ '{}' called with a string literal selects an overload that "
                                "binds a reference to the literal's decayed pointer, and CFlat "
                                "cannot keep that pointer alive in the calling frame for the "
                                "same overload; pass a named 'const char *' variable instead",
                                displayName);
            return false;
        }
        bound = std::move(retargeted);
        calls = std::move(retargetCalls);
        wrapperName = std::move(name);
        return true;
}

// A reference to an array (`const char (&)[N]`), which ends in `]`, not `&`.

// Every bound non-template C++ overload of `name` with `arity` parameters (none counts) takes
// `X *const &` at `index`: the cheap literal path needs no resolution by clang. A non-empty
// `owner` keeps instance members of that class only (keyed by bare name, `this` first).
bool LLVMBackend::CxxNonTemplateOverloadsTakePointerConstRef(const std::string& name,
                                                             const std::string& owner,
                                                             size_t arity, size_t index) const
{
        auto overloads = functionTable.find(name);
        if (overloads == functionTable.end()) return true;
        for (const auto& candidate : overloads->second)
        {
            if (!candidate.IsCxx || candidate.UniqueName.starts_with("__cflat_")
                || candidate.Parameters.size() != arity || index >= arity
                || (!owner.empty() && candidate.Parameters[0].TypeName != owner))
                continue;
            const TypeAndValue& parameter = candidate.Parameters[index];
            if (!(parameter.IsCxxRefToPointer && parameter.CxxConstRef())) return false;
        }
        return true;
}

/*
 * The C++ spelling of a non-interpolated CFlat string literal argument (escaped, NUL bytes kept),
 * for a wrapper retry that hands C++ the literal itself instead of a runtime `const char *`.
 */
bool LLVMBackend::CxxStringLiteralSpelling(const NamedVariable& arg, std::string& spelling) const
{
        auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
        if (constant == nullptr || !IsStringLiteralConstant(constant)) return false;
        auto* global = llvm::dyn_cast<llvm::GlobalVariable>(constant->stripPointerCasts());
        if (global == nullptr || !global->hasInitializer()) return false;
        auto* data = llvm::dyn_cast<llvm::ConstantDataArray>(global->getInitializer());
        if (data == nullptr || !data->isString()) return false;
        auto length = stringLiteralLenByPtr.find(global);
        if (length == stringLiteralLenByPtr.end()) return false;

        const std::string text = data->getAsString().take_front(length->second).str();
        spelling = "\"";
        for (unsigned char ch : text)
        {
            switch (ch)
            {
            case '\\': spelling += "\\\\"; break;
            case '"': spelling += "\\\""; break;
            case '?': spelling += "\\?"; break;   // no trigraph under any -std
            case '\n': spelling += "\\n"; break;
            case '\r': spelling += "\\r"; break;
            case '\t': spelling += "\\t"; break;
            default:
                // Three octal digits always, so a following digit never extends the escape.
                if (ch < 32 || ch >= 127) spelling += std::format("\\{:03o}", ch);
                else spelling += static_cast<char>(ch);
                break;
            }
        }
        if (arg.TypeAndValue.TypeName == "c8") spelling = "u8" + spelling;
        spelling += '"';
        return true;
}

bool LLVMBackend::PlanCxxOperatorScalarRetarget(const CSigEntry& bound,
                                                const std::vector<NamedVariable>& arguments,
                                                const std::string& infixOperator,
                                                std::vector<CxxScalarRetarget>& plan)
{
        plan.clear();
        for (size_t i = 0; i < bound.paramTemporarySpellings.size() && i < arguments.size(); ++i)
        {
            const std::string& spelling = bound.paramTemporarySpellings[i];
            const NamedVariable& arg = arguments[i];
            llvm::Type* source = arg.BaseType;
            if (spelling.empty() || arg.TypeAndValue.Pointer || source == nullptr
                || !(source->isIntegerTy() || source->isFloatingPointTy()))
                continue;
            CxxScalarRetarget entry;
            entry.index = i;
            entry.spelling = spelling;
            if (!MapCTypeToTypeAndValue(spelling, entry.target, true) || entry.target.Pointer)
                continue;
            llvm::Type* target = GetType(entry.target);
            if (target == nullptr || !(target->isIntegerTy() || target->isFloatingPointTy()))
                continue;
            // CFlat's call rules: widening only; an integer constant may narrow when it fits.
            bool legal = false;
            int refused = 0;  // 0 int <-> floating, 1 integer narrowing, 2 floating narrowing
            if (source->isIntegerTy() && target->isIntegerTy())
            {
                const unsigned from = source->getIntegerBitWidth();
                const unsigned to = target->getIntegerBitWidth();
                legal = to >= from || to == 1;
                if (auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary);
                    !legal && constant != nullptr)
                    legal = entry.target.IsUnsignedInteger() != -1
                        ? !constant->isNegative() && constant->getValue().getActiveBits() <= to
                        : constant->getValue().getSignificantBits() <= to;
                refused = 1;
            }
            else if (source->isFloatingPointTy() && target->isFloatingPointTy())
            {
                legal = target->getPrimitiveSizeInBits() >= source->getPrimitiveSizeInBits();
                refused = 2;
            }
            if (!legal)
            {
                std::string from = arg.LiteralIdentity;
                if (from.empty()) from = arg.TypeAndValue.TypeName;
                if (from.empty()) from = DeclaredPrimitiveIdentityForCxxArgument(arg, source);
                if (from.empty()) from = arg.InferSourceTypeName;
                if (from.empty()) from = source->isDoubleTy() ? "double"
                    : source->isFloatTy() ? "float"
                    : "i" + std::to_string(source->getPrimitiveSizeInBits());
                const std::string to = entry.target.TypeName;
                if (refused == 1)
                    LogErrorMessage("C++ operator{} cannot take a '{}' operand for its 'const {}&' "
                                    "parameter: integer narrowing is not allowed at a call "
                                    "argument - cast it explicitly with '({})'",
                                    { infixOperator, from, to, to });
                else if (refused == 2)
                    LogErrorMessage("C++ operator{} cannot take a '{}' operand for its 'const {}&' "
                                    "parameter: floating narrowing is not allowed at a call "
                                    "argument - cast it explicitly with '({})'",
                                    { infixOperator, from, to, to });
                else
                    LogErrorMessage("C++ operator{} cannot take a '{}' operand for its 'const {}&' "
                                    "parameter: an int <-> floating conversion is not allowed at a "
                                    "call argument - cast it explicitly with '({})'",
                                    { infixOperator, from, to, to });
            }
            plan.push_back(std::move(entry));
        }
        return !plan.empty();
}

void LLVMBackend::StageCxxOperatorScalarArguments(std::vector<NamedVariable>& arguments,
                                                  const std::vector<CxxScalarRetarget>& plan)
{
        for (const CxxScalarRetarget& entry : plan)
        {
            NamedVariable& arg = arguments[entry.index];
            llvm::Type* targetType = GetType(entry.target);
            llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
            if (targetType == nullptr || value == nullptr) continue;
            // The caller's slot is the C++ full-expression temporary the wrapper's const S& binds.
            auto* slot = AllocaAtEntry(targetType, nullptr, "cxx.operator.scalar");
            CreateAssignment(value, slot, arg.TypeAndValue.IsUnsignedInteger() != -1);
            arg.Primary = builder->CreateLoad(targetType, slot);
            arg.BaseType = targetType;
            arg.Storage = slot;
            arg.TypeAndValue = entry.target;
            arg.LiteralIdentity.clear();
            arg.InferSourceTypeName.clear();
            arg.IsRvalue = true;
            arg.CallerName.clear();
        }
}

namespace {
// The declarator of a canonical function type spelling without cv words: `int (*const &)(int)` -> "*&".
std::string CxxOutermostDeclarator(const std::string& spelling)
{
    std::string text = spelling;
    for (std::string found = "?"; !found.empty(); )
    {
        found.clear();
        int angle = 0;
        for (size_t i = 0; i + 1 < text.size() && found.empty(); ++i)
        {
            if (text[i] == '<') ++angle;
            else if (text[i] == '>') --angle;
            else if (angle == 0 && text[i] == '(')
            {
                if (text[i + 1] != '*' && text[i + 1] != '&') break;
                int depth = 0;
                size_t close = i;
                for (; close < text.size(); ++close)
                    if (text[close] == '(') ++depth;
                    else if (text[close] == ')' && --depth == 0) break;
                found = text.substr(i + 1, close - i - 1);
            }
        }
        if (!found.empty()) text = found;
        else if (text == spelling) return {};
    }
    std::string result;
    for (size_t i = 0; i < text.size(); )
    {
        if (text.compare(i, 5, "const") == 0) i += 5;
        else if (text.compare(i, 8, "volatile") == 0) i += 8;
        else if (std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        else result += text[i++];
    }
    return result;
}

// `operator<<int>` lexes as `operator<<`: a name ending in '<' takes a space before its '<'.
std::string TemplateNameJoin(const std::string& name, const std::string& suffix)
{
    return name + (name.ends_with('<') ? " " : "") + suffix;
}
// Restores the unnamed-enum macro suppression flag on every return path of a request.
class MacroIdentityRestore
{
public:
        explicit MacroIdentityRestore(bool& flag) : flag_(flag), saved_(flag) {}
        ~MacroIdentityRestore() { flag_ = saved_; }
        MacroIdentityRestore(const MacroIdentityRestore&) = delete;
        MacroIdentityRestore& operator=(const MacroIdentityRestore&) = delete;

private:
        bool& flag_;
        bool saved_;
};
}

// One closure argument per distinct C++ closure class: a C++ closure result has one of those classes.
static std::vector<const LLVMBackend::NamedVariable*> CxxClosureResultSources(
        const std::vector<LLVMBackend::NamedVariable>& arguments)
{
        std::vector<const LLVMBackend::NamedVariable*> sources;
        for (const auto& argument : arguments)
        {
            const std::string signature = argument.RareFields.get().CxxClosureSignature;
            if (!signature.empty() && std::none_of(sources.begin(), sources.end(), [&](const auto* source) {
                    return source->RareFields.get().CxxClosureSignature == signature;
                }))
                sources.push_back(&argument);
        }
        return sources;
}

// The CFlat type of a C++ closure result of `source`'s class: an owning Lambda of the same signature.
static LLVMBackend::TypeAndValue CxxClosureResultTypeOf(const LLVMBackend::NamedVariable& source)
{
        LLVMBackend::TypeAndValue type = source.HasOriginalArgumentType
            ? source.OriginalArgumentType.get() : source.TypeAndValue;
        type.TypeName = "__closure_fat_ptr";
        type.Pointer = false;
        type.ElemPointer = false;
        type.PointerDepth = 0;
        type.IsAlias = false;
        type.IsRvalueRef = false;
        type.IsCxxRefToPointer = false;
        type.DropCxxRef();
        type.IsFunctionPointer = true;
        return type;
}

// A failed request with an unnamed-enum macro argument is retried with the macro as int (master's
// path), so the enum-identity overload never turns a working master call into a refusal.
// The type names a function value's signature spells: a wrapper that writes the pointer type needs
// the headers that declare them (std.swap of two function<int(std.complex<float>)> variables).
std::vector<std::string> LLVMBackend::FunctionValueSignatureTypes(const NamedVariable& arg) const
{
    const TypeAndValue* type = arg.TypeAndValue.IsFunctionPointer ? &arg.TypeAndValue
        : arg.HasOriginalArgumentType && arg.OriginalArgumentType.get().IsFunctionPointer
            ? &arg.OriginalArgumentType.get() : nullptr;
    if (type == nullptr) return {};
    TypeAndValue ret;
    std::vector<TypeAndValue> params;
    UnpackFuncPtrSignature(*type, ret, params);
    std::vector<std::string> names;
    if (!ret.TypeName.empty()) names.push_back(ret.TypeName);
    for (const TypeAndValue& param : params) names.push_back(param.TypeName);
    return names;
}

// A container element of function<> type carries only the encoded name; spell it like a variable.
void LLVMBackend::DecodeThinElementArguments(std::vector<NamedVariable>& arguments)
{
    for (NamedVariable& argument : arguments)
    {
        // A loaded element leaves TypeName empty and keeps the encoded name as its source type.
        if (argument.TypeAndValue.Pointer || !argument.TypeAndValue.TypeName.empty()) continue;
        const std::string name = ResolveTypeAlias(argument.InferSourceTypeName);
        if (!IsThinEncodedClosureType(name)) continue;
        if (const TypeAndValue* thin = GetEncodedClosureType(name))
        {
            argument.TypeAndValue = *thin;
            argument.InferSourceTypeName = thin->TypeName;
        }
    }
}

bool LLVMBackend::RequestCxxFunctionTemplate(const std::string& functionName,
                                             const std::string& ownerType,
                                             const std::vector<std::string>& explicitArgs,
                                             std::vector<NamedVariable>& arguments,
                                             const std::vector<CxxBraceArgument>& braceArguments,
                                             std::string& registeredName,
                                             std::string& error,
                                             const std::string& infixOperator,
                                             bool uniqueRegistration)
{
        DecodeThinElementArguments(arguments);
        MacroIdentityRestore restore(cxxMacroIdentitySuppressed_);
        // The first attempt clears argument storage, so the retry decision and the retry's
        // arguments are taken from a snapshot made before it.
        const bool macroRetryable = !cxxMacroIdentitySuppressed_
            && HasUnnamedEnumMacroArgument(arguments);
        std::vector<NamedVariable> pristine;
        if (macroRetryable) pristine = arguments;
        // A wrapper takes function values as void*: judge them against the callee clang selected.
        const auto judged = [&] {
            JudgeCxxTemplateCallbacks(registeredName, ownerType, arguments);
            return true;
        };
        if (RequestCxxFunctionTemplateOnce(functionName, ownerType, explicitArgs, arguments,
                                           braceArguments, registeredName, error, infixOperator,
                                           uniqueRegistration))
            return judged();
        if (!macroRetryable) return false;
        arguments = std::move(pristine);
        cxxMacroIdentitySuppressed_ = true;
        DropUnnamedEnumMacroIdentity(arguments);
        return RequestCxxFunctionTemplateOnce(functionName, ownerType, explicitArgs, arguments,
                                              braceArguments, registeredName, error, infixOperator,
                                              uniqueRegistration)
            && judged();
}

namespace
{
// Splits a member's canonical function type `R (P...) const &&` into `R (P...)` and its trailing
// cv/ref qualifiers; false when anything else (noexcept, a trailing return) follows the list.
bool SplitCxxMethodQualifiers(const std::string& type, std::string& base, std::string& qualifiers)
{
    base = type;
    qualifiers.clear();
    for (bool stripped = true; stripped && !base.empty() && base.back() != ')';)
    {
        stripped = false;
        for (const char* token : { " &&", " &", " const", " volatile" })
        {
            const std::string t = token;
            if (base.size() > t.size() && base.compare(base.size() - t.size(), t.size(), t) == 0)
            {
                qualifiers = t + qualifiers;
                base.resize(base.size() - t.size());
                stripped = true;
                break;
            }
        }
    }
    return !base.empty() && base.back() == ')';
}
}

bool LLVMBackend::RequestCxxFunctionTemplateOnce(const std::string& functionName,
                                                 const std::string& ownerType,
                                             const std::vector<std::string>& explicitArgs,
                                             std::vector<NamedVariable>& arguments,
                                             const std::vector<CxxBraceArgument>& braceArguments,
                                             std::string& registeredName,
                                             std::string& error,
                                             const std::string& infixOperator,
                                             bool uniqueRegistration)
{
        error.clear();
        lastCxxRequestClangRejected_ = false;
        lastCxxRequestNoViableAtRequest_ = false;
        registeredName.clear();
        if (auto ambiguous = cxxAmbiguousAnonTemplates_.find(functionName);
            ambiguous != cxxAmbiguousAnonTemplates_.end())
        {
            error = ambiguous->second;
            return false;
        }
        const bool hasDirectConstructionArgument = std::any_of(
            arguments.begin(), arguments.end(), [](const auto& argument) {
                return argument.IsCxxDirectConstruction;
            });
        const std::string lookupName = ownerType.empty()
            ? functionName : ownerType + "." + functionName;
        std::string templateName = lookupName;
        if (!ownerType.empty())
            if (std::string resolved = ResolveCxxFunctionTemplateName(ownerType, functionName);
                !resolved.empty())
                templateName = std::move(resolved);
        // A '#' prefix marks a NON-TYPE (integer) explicit template argument; the rest of this
        // function needs both the bare spelling for display and the tag for C++ emission.
        auto isValueArg = [](const std::string& a) { return a.starts_with("#"); };
        auto displayArg = [&](const std::string& a) {
            return isValueArg(a) ? a.substr(1) : a;
        };
        auto templatesIt = cxxFunctionTemplates_.find(templateName);
        if (templatesIt == cxxFunctionTemplates_.end())
        {
            if (!explicitArgs.empty())
            {
                std::string args;
                for (size_t i = 0; i < explicitArgs.size(); ++i)
                    args += (i == 0 ? "" : ", ") + displayArg(explicitArgs[i]);
                error = std::format("no C++ function template '{}' accepts explicit template "
                                    "arguments <{}>", lookupName, args);
            }
            return false;
        }
        for (NamedVariable& argument : arguments)
        {
            LowerNonCapturingClosureForCxx(argument);
            if (std::string refusal = CxxClosureArgumentRefusal(argument, lookupName,
                                                                nullptr, true);
                !refusal.empty())
            {
                error = std::move(refusal);
                return false;
            }
        }

        // A fixed array argument reaches C++ decayed as a prvalue pointer to element zero.
        auto cxxCharPointerJoinIsConst = [&](const NamedVariable& arg) {
            if (arg.TypeAndValue.Pointer && arg.TypeAndValue.PointeeConstBit()) return true;
            if (arg.Primary == nullptr || !JoinIsCharPointer(arg.Primary)) return false;
            for (const llvm::Value* arm : JoinArmValues(arg.Primary))
            {
                if (const auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arm);
                    constant != nullptr
                    && IsStringLiteralConstant(const_cast<llvm::Constant*>(constant)))
                    return true;
                const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
                if (load == nullptr) continue;
                const TypeAndValue* declared =
                    FindDeclaredTypeAndValueForStorage(load->getPointerOperand());
                if (declared != nullptr && declared->Pointer && declared->PointeeConstBit())
                    return true;
            }
            return false;
        };
        auto cxxCharPointerJoinHasMixedPointeeConst = [&](const NamedVariable& arg) {
            if (arg.Primary == nullptr || !JoinIsCharPointer(arg.Primary)) return false;
            std::optional<bool> firstPointeeConst;
            for (const llvm::Value* arm : JoinArmValues(arg.Primary))
            {
                bool pointeeConst = false;
                if (const auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arm);
                    constant != nullptr
                    && IsStringLiteralConstant(const_cast<llvm::Constant*>(constant)))
                    pointeeConst = true;
                else
                {
                    const auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arm);
                    if (load == nullptr) return false;
                    const TypeAndValue* declared =
                        FindDeclaredTypeAndValueForStorage(load->getPointerOperand());
                    if (declared == nullptr || !declared->Pointer) return false;
                    pointeeConst = declared->PointeeConstBit();
                }
                if (firstPointeeConst && *firstPointeeConst != pointeeConst) return true;
                firstPointeeConst = pointeeConst;
            }
            return false;
        };
        auto cflatTypeOf = [&](const NamedVariable& arg) {
            if (IsCxxNullTypedArgument(arg)) return std::string("std.nullptr_t");
            std::string type = CxxUnnamedEnumAliasForArgument(arg);
            const bool unnamedEnumAlias = !type.empty();
            if (type.empty())
                type = !arg.LiteralIdentity.empty()
                    ? arg.LiteralIdentity.get() : arg.TypeAndValue.TypeName;
            const bool arrayBaseType = llvm::isa_and_nonnull<llvm::ArrayType>(arg.BaseType);
            bool pointer = arg.TypeAndValue.Pointer && !arrayBaseType;
            llvm::Type* valueType = arg.Primary != nullptr ? arg.Primary->getType() : arg.BaseType;
            // Unscoped C++ enums lowered to integers keep their identity only at the source.
            if (!unnamedEnumAlias && !arg.InferSourceTypeName.empty()
                && (IsCxxForeignNamespace(arg.InferSourceTypeName)
                    || IsCxxForeignTypeRegistered(arg.InferSourceTypeName)
                    || (cxxTypeOwnerGroup_.count(arg.InferSourceTypeName) != 0
                        && cxxUnnamedEnumAliases_.count(arg.InferSourceTypeName) == 0))
                && (!ResolveEnumTypeName(arg.InferSourceTypeName).empty()
                    || enumBackingTypes.count(arg.InferSourceTypeName) != 0))
                type = arg.InferSourceTypeName;
            if (arg.LiteralIdentity.empty()
                && (arg.InferSourceTypeName == "float" || arg.InferSourceTypeName == "double"
                    || arg.InferSourceTypeName == "longdouble"))
                type = arg.InferSourceTypeName;
            // An arithmetic result keeps its C++ type (`l + 1` is `long`, not the i64 TypeName).
            if (std::string arith = CxxArithIdentityForArgument(arg, valueType); !arith.empty())
                type = arith;
            // The declared primitive identity outranks the machine-type guess below, which
            // cannot tell `char` from `i8` or `long` from `i64`.
            if (type.empty()) type = DeclaredPrimitiveIdentityForCxxArgument(arg, valueType);
            // A conditional can have a pointer LLVM value but no source TypeName; infer its C++
            // character-pointer identity from the join arms, as InferImplicitCxxArgumentType does.
            if (arg.Primary != nullptr && arg.Primary->getType()->isPointerTy()
                && JoinIsCharPointer(arg.Primary))
            {
                // Keep an identity already proven (`c8` for u8 literal arms).
                if (type.empty()) type = "char";
                pointer = true;
            }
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
                    if (bits == 1) type = "bool";
                    else if (llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary) != nullptr)
                        type = bits > 32 ? "i64" : "int";
                    else type = bits <= 8 ? "i8" : bits <= 16 ? "short"
                        : bits <= 32 ? "int" : "i64";
                }
                else if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(valueType))
                    type = st->getName().str();
                if (type.empty()) type = arg.InferSourceTypeName;
            }
            if (pointer)
            {
                type += "*";
                // A recorded depth of 3+ spells every level; depth 1-2 keep the shape bits.
                if (arg.TypeAndValue.ValuePointerDepth() >= 3)
                    type.append(arg.TypeAndValue.ValuePointerDepth() - 1, '*');
                else if (arg.TypeAndValue.ElemPointer
                    || (arg.IsCxxAddressOfPointerValue
                        && arg.TypeAndValue.PointerDepth >= 2))
                    type += "*";
            }
            if (IsCxxFixedArrayArgument(arg))
            {
                if (pointer && arg.TypeAndValue.ElemPointer) return std::string();
                type += "*";
            }
            return type;
        };
        auto cxxStringLiteralArrayForArgument = [&](const NamedVariable& arg,
                                                   size_t parameterIndex) {
            if (std::string direct = CxxStringLiteralArrayLvalue(arg, parameterIndex);
                !direct.empty())
                return direct;
            // A u8 join keeps the decayed `const char8_t *` spelling: the slot below is `const char *`.
            if (arg.Primary == nullptr || arg.TypeAndValue.TypeName == "c8"
                || (!llvm::isa<llvm::SelectInst>(arg.Primary)
                    && !llvm::isa<llvm::PHINode>(arg.Primary)))
                return std::string();
            std::optional<size_t> literalLength;
            for (const llvm::Value* arm : JoinArmValues(arg.Primary))
            {
                const auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arm);
                if (constant == nullptr
                    || !IsStringLiteralConstant(const_cast<llvm::Constant*>(constant)))
                    return std::string();
                auto length = stringLiteralLenByPtr.find(const_cast<llvm::Constant*>(constant));
                if (length == stringLiteralLenByPtr.end())
                    if (const auto* global = llvm::dyn_cast<llvm::GlobalVariable>(
                            constant->stripPointerCasts()))
                        length = stringLiteralLenByPtr.find(
                            const_cast<llvm::GlobalVariable*>(global));
                if (length == stringLiteralLenByPtr.end()
                    || (literalLength && *literalLength != length->second))
                    return std::string();
                literalLength = length->second;
            }
            if (!literalLength) return std::string();
            return std::format("(*reinterpret_cast<const char (*)[{}]>(p{}))", *literalLength + 1,
                               parameterIndex);
        };
        auto cxxTemplateArgumentSpelling = [&](const std::string& type,
                                               std::string& spelling) {
            std::string base = type;
            int pointerDepth = 0;
            while (!base.empty() && base.back() == '*')
            {
                base.pop_back();
                ++pointerDepth;
            }
            if (std::string unnamed = CxxUnnamedEnumTypeSpelling(base); !unnamed.empty())
            {
                spelling = std::move(unnamed);
                for (int i = 0; i < pointerDepth; ++i) spelling += " *";
                return true;
            }
            const std::string enumKey = ResolveEnumTypeName(base);
            if (!enumKey.empty()
                && (IsCxxForeignNamespace(enumKey) || IsCxxForeignTypeRegistered(enumKey)
                    || (cxxTypeOwnerGroup_.count(enumKey) != 0
                        && cxxUnnamedEnumAliases_.count(enumKey) == 0
                        && cxxUnnamedEnumAliases_.count(base) == 0)))
            {
                spelling = enumKey;
                for (size_t pos = 0; (pos = spelling.find('.', pos)) != std::string::npos; pos += 2)
                    spelling.replace(pos, 1, "::");
                for (int i = 0; i < pointerDepth; ++i) spelling += " *";
                return true;
            }
            return CxxSpellingForCflatType(type, spelling);
        };
        auto displayTypeOf = [&](const NamedVariable& arg) {
            if (!arg.RareFields.get().CxxClosureDisplay.empty()) return arg.RareFields.get().CxxClosureDisplay;
            const std::string displayName = DisplayTypeNameForDiagnostic(arg.TypeAndValue.TypeName);
            if (displayName != arg.TypeAndValue.TypeName) return displayName;
            if (arg.TypeAndValue.IsFunctionPointer && arg.TypeAndValue.IsThinFnPtr())
                return "function<" + FuncPtrSpellingOf(arg.TypeAndValue) + ">";
            std::string type = cflatTypeOf(arg);
            // VOLREF: spell the volatile of a pointee and of the pointer object itself.
            const TypeAndValue& argType = arg.TypeAndValue;
            if (argType.Pointer && (argType.IsCxxPointeeVolatile || argType.CxxVolatileMask != 0)
                && !IsCxxFixedArrayArgument(arg))
            {
                TypeAndValue named = argType;
                if (named.TypeName.empty()) named.TypeName = arg.InferSourceTypeName;
                std::string volatileSpelling;
                if (!named.TypeName.empty() && CxxPointerTypeSpelling(named, volatileSpelling))
                    type = volatileSpelling;
            }
            if (argType.Pointer && argType.CxxTopLevelVolatile && !type.empty()) type += " volatile";
            return type.empty() ? std::string("<no C++ spelling>") : type;
        };
        auto braceForArgument = [&](size_t index) -> const CxxBraceArgument* {
            for (const auto& brace : braceArguments)
                if (brace.argumentIndex == index) return &brace;
            return nullptr;
        };
        auto braceElementSpelling = [&](const CxxBraceArgument& brace,
                                        const std::string& targetParameter) {
            std::string target = CxxBraceTargetElementSpelling(targetParameter);
            bool targetIsCxxRecord = false;
            if (!target.empty())
                for (const auto& [cflatName, cxxSpelling] : cxxCflatToCxxSpelling_)
                    if (cxxSpelling == target && IsCxxRecord(cflatName))
                    {
                        targetIsCxxRecord = true;
                        break;
                    }
            if (!target.empty() && !(targetIsCxxRecord && brace.allIntegerLiterals)) return target;
            std::string spelling;
            for (const auto& element : brace.elements)
            {
                std::string cflatType = cflatTypeOf(element);
                if (cflatType.empty()) return std::string();
                if (!element.TypeAndValue.Pointer
                    && (dataStructures.count(element.TypeAndValue.TypeName) != 0
                        || element.TypeAndValue.TypeName == "string"))
                    return std::string();
                std::string one;
                const bool stringLiteral = [&] {
                    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(element.Primary);
                    return constant != nullptr && IsStringLiteralConstant(constant);
                }();
                if ((element.TypeAndValue.TypeName == "char"
                        && element.TypeAndValue.Pointer && element.IsRvalue)
                    || stringLiteral)
                    one = "const char *";
                else if (brace.allIntegerLiterals && !element.TypeAndValue.Pointer)
                    one = targetIsCxxRecord ? "int" : "long";
                else if (!CxxSpellingForCflatType(cflatType, one))
                    return std::string();
                if (spelling.empty()) spelling = one;
                else if (spelling != one) return std::string();
            }
            return spelling;
        };
        std::string argumentDisplay;
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            if (i != 0) argumentDisplay += ", ";
            argumentDisplay += displayTypeOf(arguments[i]);
        }
        auto noMatch = [&](const std::string& extra = std::string()) {
            std::string displayedName = lookupName;
            if (!explicitArgs.empty())
            {
                displayedName += "<";
                for (size_t i = 0; i < explicitArgs.size(); ++i)
                    displayedName += (i == 0 ? "" : ", ") + displayArg(explicitArgs[i]);
                displayedName += ">";
            }
            error = std::format("no instantiation of C++ function template '{}' accepts these "
                                "argument types ({})", displayedName, argumentDisplay);
            if (!extra.empty()) error += " (clang: " + extra + ")";
            if (!ownerType.empty())
            {
                /*
                 * Stored causes are per member, not per call: attach one only when it cannot belong
                 * to a sibling overload - exactly one same-name same-arity member carries a cause,
                 * and the name-keyed refusal is used only for a name with a single member.
                 */
                const size_t dot = functionName.rfind('.');
                const std::string bareName = dot == std::string::npos
                    ? functionName : functionName.substr(dot + 1);
                size_t sameName = 0;
                if (auto record = cxxRecordEntries_.find(ownerType);
                    record != cxxRecordEntries_.end())
                {
                    const cflat_cinterop::RawCxxMember* only = nullptr;
                    size_t withCause = 0;
                    for (const auto& member : Pin(record->second.members))
                    {
                        if (member.name != bareName) continue;
                        ++sameName;
                        if (member.paramTypes.size() != arguments.size()
                            || !member.bindRefusal.starts_with("cannot be instantiated")
                            || member.refusalCause.empty())
                            continue;
                        ++withCause;
                        only = &member;
                    }
                    if (withCause == 1)
                    {
                        const std::string causeLine = CxxFirstDiagnosticLine(only->refusalCause);
                        if (!causeLine.empty() && error.find(causeLine) == std::string::npos)
                            error += std::format(" (clang: {})", causeLine);
                    }
                }
                const CxxClassInfo* info = sameName <= 1 ? GetCxxClassInfo(ownerType) : nullptr;
                if (info != nullptr)
                {
                    if (auto refusal = info->refusedMembers.find(bareName);
                        refusal != info->refusedMembers.end())
                    {
                        const size_t note = refusal->second.find(" (clang: ");
                        const size_t end = note == std::string::npos
                            ? std::string::npos : refusal->second.find(')', note + 9);
                        if (end != std::string::npos)
                        {
                            const std::string clause = refusal->second.substr(note, end - note + 1);
                            if (error.find(clause) == std::string::npos) error += clause;
                        }
                    }
                }
            }
            return false;
        };

        // How many explicit template arguments a candidate can take, and whether argument i may
        // be a non-type (integer) one. A template-parameter PACK makes the count unbounded.
        auto explicitCapacity = [](const cflat_cinterop::RawFunctionTemplate& c) -> size_t {
            const std::string& kinds = c.templateParameterKinds;
            if (kinds.empty()) return c.typeParameterCount;
            if (kinds.find('P') != std::string::npos) return (size_t)-1;
            return kinds.size();
        };
        auto kindsAccept = [&](const cflat_cinterop::RawFunctionTemplate& c) {
            const std::string& kinds = c.templateParameterKinds;
            if (kinds.empty()) return std::all_of(explicitArgs.begin(), explicitArgs.end(),
                                                  [&](const std::string& a) { return !isValueArg(a); });
            for (size_t i = 0; i < explicitArgs.size(); ++i)
            {
                if (i >= kinds.size()) return kinds.back() == 'P';
                const bool wantsValue = kinds[i] == 'N' || kinds[i] == 'd';
                if (wantsValue != isValueArg(explicitArgs[i])) return false;
            }
            return true;
        };
        const cflat_cinterop::RawFunctionTemplate* selected = nullptr;
        // Pass 0 prefers a candidate whose template-parameter kinds line up with what was
        // written; pass 1 falls back to arity alone (overloads of one C++ name share a spelling,
        // so the generated wrapper lets C++ overload resolution have the final say).
        for (int pass = 0; pass < 2 && selected == nullptr; ++pass)
        for (const auto& candidate : templatesIt->second)
        {
            const bool instance = candidate.kind == cflat_cinterop::RawFunctionTemplate::InstanceMember;
            const bool kindMatches = ownerType.empty()
                ? candidate.kind == cflat_cinterop::RawFunctionTemplate::Free
                    || candidate.kind == cflat_cinterop::RawFunctionTemplate::StaticMember
                : candidate.kind == cflat_cinterop::RawFunctionTemplate::InstanceMember
                    || candidate.kind == cflat_cinterop::RawFunctionTemplate::StaticMember;
            if (!kindMatches || explicitArgs.size() > explicitCapacity(candidate)) continue;
            if (!IsCxxOfferedTemplate(candidate)) continue;
            if (pass == 0 && !kindsAccept(candidate)) continue;
            if (instance && arguments.empty()) continue;
            const unsigned arity = (unsigned)arguments.size() - (instance ? 1u : 0u);
            if (arity < candidate.minArity || arity > candidate.maxArity) continue;
            selected = &candidate;
            break;
        }
        if (selected == nullptr) return noMatch();

        const size_t functionArgumentOffset = selected->kind
            == cflat_cinterop::RawFunctionTemplate::InstanceMember ? 1u : 0u;
        for (size_t i = functionArgumentOffset; i < arguments.size(); ++i)
        {
            size_t parameterIndex = i - functionArgumentOffset;
            if (selected->hasParameterPack && !selected->parameterTypes.empty()
                && parameterIndex >= selected->parameterTypes.size() - 1)
                parameterIndex = selected->parameterTypes.size() - 1;
            if (parameterIndex >= selected->forwardingReferenceTemplateParameterIndices.size()
                || parameterIndex >= selected->forwardingReferenceParameters.size()
                || !selected->forwardingReferenceParameters[parameterIndex]
                // A bit-field skips only a const reference (a copy); a `U&&` / `U&` deduces `T&`.
                || (arguments[i].IsBitfieldLvalue
                    ? parameterIndex < selected->parameterTypes.size()
                        && (CxxSpellingCv(selected->parameterTypes[parameterIndex]) & 1) != 0
                    : IsCxxRvalueReferenceArgument(arguments[i])))
                continue;

            const unsigned templateParameterIndex =
                selected->forwardingReferenceTemplateParameterIndices[parameterIndex];
            if (templateParameterIndex >= explicitArgs.size()
                || isValueArg(explicitArgs[templateParameterIndex])
                || explicitArgs[templateParameterIndex].find('&') != std::string::npos)
                continue;

            const std::string argumentType = cflatTypeOf(arguments[i]);
            if (argumentType.empty()) continue;
            std::string explicitTypeSpelling;
            std::string argumentTypeSpelling;
            const std::string explicitType = displayArg(explicitArgs[templateParameterIndex]);
            if (!CxxSpellingForCflatType(explicitType, explicitTypeSpelling))
                explicitTypeSpelling = explicitType;
            if (!CxxSpellingForCflatType(argumentType, argumentTypeSpelling))
                argumentTypeSpelling = argumentType;
            if (explicitTypeSpelling != argumentTypeSpelling) continue;

            const std::string parameterName = parameterIndex < selected->parameterNames.size()
                && !selected->parameterNames[parameterIndex].empty()
                    ? selected->parameterNames[parameterIndex] : "argument";
            error = std::format(
                "parameter '{}' of '{}' is an rvalue reference; pass 'move <arg>' or a temporary",
                parameterName, lookupName);
            return false;
        }

        std::string ownerSpelling;
        if (selected->kind != cflat_cinterop::RawFunctionTemplate::Free)
        {
            if (!CxxSpellingForCflatType(ownerType, ownerSpelling)
                && !CxxSpellingForCflatType(selected->owner, ownerSpelling))
                return noMatch("the C++ receiver type is not registered");
        }
        std::vector<std::string> parameterSpellings;
        std::vector<std::string> callArguments;
        std::vector<std::pair<size_t, size_t>> functionPointerCallerSlots;
        // (wrapper parameter, the direct-construction argument whose slot the wrapper takes).
        std::vector<std::pair<size_t, TypeAndValue>> constructionFunctionPointerSlots;
        // (call argument index, C++ literal spelling) for the literal retry below.
        std::vector<std::pair<size_t, std::string>> literalCallArguments;
        // CFlat's argument type may omit top-level cv that the wrapper must preserve.
        bool cvSpelled = false;
        if (selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember)
        {
            const NamedVariable& receiver = arguments.front();
            std::string receiverSpelling = ownerSpelling;
            // `p->` keeps p's flags on the object: pointee const makes it const, while
            // CxxConstRef() on a pointer shape (`T *const &`) is the slot, not the object.
            const bool receiverIsConst = CxxConstReceiverKind(receiver) != 0;
            cvSpelled = receiverIsConst;
            const bool receiverIsRvalue = IsCxxObjectRvalue(receiver);
            const std::string receiverReference = receiverIsRvalue ? " &&" : " &";
            if (receiver.TypeAndValue.Pointer)
            {
                receiverSpelling = (receiverIsConst ? "const " : "") + receiverSpelling + " *";
                callArguments.push_back("p0->" + selected->memberName);
            }
            else
            {
                receiverSpelling = (receiverIsConst ? "const " : "") + receiverSpelling
                    + receiverReference;
                callArguments.push_back(receiverIsRvalue
                    ? "static_cast<" + receiverSpelling.substr(0,
                        receiverSpelling.size() - receiverReference.size()) + "&&>(p0)."
                        + selected->memberName
                    : "p0." + selected->memberName);
            }
            parameterSpellings.push_back(std::move(receiverSpelling));
        }
        /*
         * A declared parameter that is a NON-CONST LVALUE REFERENCE ("U &", "int &", "U *&",
         * "A &..."), read off clang's spelling. A reference to const ("const U &", "U *const &")
         * and an rvalue/forwarding reference are not.
         */
        auto nonConstLvalueReference = [](std::string type) {
            if (type.ends_with("...")) type.resize(type.size() - 3);
            while (!type.empty() && type.back() == ' ') type.pop_back();
            if (!type.ends_with("&") || type.ends_with("&&")) return false;
            type.pop_back();
            while (!type.empty() && type.back() == ' ') type.pop_back();
            if (type.ends_with("const") || type.ends_with("volatile")) return false;
            return type.find('*') != std::string::npos || !type.starts_with("const ");
        };
        auto isReference = [](std::string type) {
            if (type.ends_with("...")) type.resize(type.size() - 3);
            while (!type.empty() && type.back() == ' ') type.pop_back();
            return type.ends_with("&") || IsCxxArrayReferenceSpelling(type);
        };
        auto templateParameterAt = [](const cflat_cinterop::RawFunctionTemplate& c,
                                      size_t index) -> const std::string* {
            if (c.hasParameterPack && !c.parameterTypes.empty()
                && index >= c.parameterTypes.size() - 1)
                index = c.parameterTypes.size() - 1;
            return index < c.parameterTypes.size() ? &c.parameterTypes[index] : nullptr;
        };
        // Every same-kind, arity-fitting template of this name, i.e. the set clang resolves over.
        auto fittingTemplates = [&](auto&& visit) {
            const bool wantInstance = selected->kind
                == cflat_cinterop::RawFunctionTemplate::InstanceMember;
            const unsigned arity = (unsigned)arguments.size() - (wantInstance ? 1u : 0u);
            for (const auto& c : templatesIt->second)
                if ((c.kind == cflat_cinterop::RawFunctionTemplate::InstanceMember) == wantInstance
                    && arity >= c.minArity && arity <= c.maxArity && IsCxxOfferedTemplate(c))
                    visit(c);
        };
        // A scalar at a reference position is spelled by value category; see the registration.
        bool categorySensitive = false;
        size_t flatParameterIndex = parameterSpellings.size();
        bool closureArgument = false;   // a CFlat closure crosses as a per-call __cflat_closure<>
        FunctionSymbol::CxxClosureResultKind closureResultKind =
            FunctionSymbol::CxxClosureResultKind::None;
        TypeAndValue closureResultType;
        bool literalArrayArgument = false;   // its `const char[N]` is in the call: one per N
        std::vector<size_t> literalArrayParams;   // wrapper parameters holding such a literal
        std::map<size_t, std::pair<size_t, std::string>> scalarBackedParams;
        std::map<size_t, std::pair<size_t, std::string>> classBackedParams;
        std::string wrapperBodyPrefix;
        bool wrapperNeedsInitializerList = false;
        /*
         * T-constst3: a deferred `?:` into a static member template's `const place &` slot. The selector
         * and each place leaf are wrapper parameters; the wrapper spells the conditional, so clang types it.
         */
        auto appendDeferredTernary = [&](NamedVariable& construction, std::string& expression) -> bool {
            std::string defaultSpelling;
            if (!CxxSpellingForCflatType(construction.RareFields.get().CxxDirectConstructionType, defaultSpelling))
                return false;
            std::vector<std::string> childNames;
            for (size_t c = 0; c < construction.RareFields.get().CxxDirectConstructionArguments.size(); ++c)
            {
                const NamedVariable& child = construction.RareFields.get().CxxDirectConstructionArguments[c];
                std::string spelling = "int";
                if (c != 0)
                {
                    if (IsCxxFunctionDesignatorArgument(child)) return false;
                    if (!CxxSpellingForCflatType(child.TypeAndValue.TypeName, spelling)) return false;
                    spelling = (child.TypeAndValue.IsConstObject() ? "const " : "") + spelling + " &";
                }
                childNames.push_back("p" + std::to_string(flatParameterIndex++));
                parameterSpellings.push_back(std::move(spelling));
            }
            const std::string& shape = construction.RareFields.get().CxxDeferredTernaryShape;
            expression.clear();
            for (size_t at = 0; at < shape.size(); )
            {
                if (shape[at] != '@') { expression += shape[at++]; continue; }
                ++at;
                if (at < shape.size() && shape[at] == 'S') { expression += childNames.front(); ++at; continue; }
                if (at < shape.size() && shape[at] == 'D') { expression += defaultSpelling + "()"; ++at; continue; }
                if (at < shape.size() && shape[at] == 'G') { ++at; continue; }
                if (at < shape.size() && (shape[at] == 'F' || shape[at] == 'M')) return false;
                size_t end = at;
                while (end < shape.size() && std::isdigit(static_cast<unsigned char>(shape[end]))) ++end;
                if (end == at) return false;
                const size_t child = static_cast<size_t>(std::stoul(shape.substr(at, end - at)));
                if (child == 0 || child >= childNames.size()) return false;
                expression += childNames[child];
                at = end;
            }
            return true;
        };
        auto appendDirectConstruction = [&](NamedVariable& construction,
                                             auto&& self,
                                             std::string& expression) -> bool {
            if (!construction.IsCxxDirectConstruction) return false;
            if (!construction.RareFields.get().CxxDeferredTernaryShape.empty())
                return appendDeferredTernary(construction, expression);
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
            std::vector<std::string> constructorArguments;
            auto hasExactReferenceParameter = [&](size_t index,
                                                   const std::string& spelling,
                                                   bool functionPointer = false,
                                                   bool rvalueReference = false) {
                auto record = cxxRecordEntries_.find(construction.RareFields.get().CxxDirectConstructionType);
                if (record == cxxRecordEntries_.end()) return false;
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                        || member.paramTypes.size()
                            < construction.RareFields.get().CxxDirectConstructionArguments.size() + 1)
                        continue;
                    bool fits = true;
                    for (size_t n = construction.RareFields.get().CxxDirectConstructionArguments.size() + 1;
                         n < member.paramTypes.size(); ++n)
                        if ((n >= member.defaultArgs.size() || member.defaultArgs[n].kind.empty())
                            && !(n + 1 == member.paramTypes.size()
                                && member.paramTypes[n].ends_with("...")))
                        { fits = false; break; }
                    if (!fits || index + 1 >= member.paramTypes.size()) continue;
                    const std::string& parameter = member.paramTypes[index + 1];
                    const bool isRvalueReference = parameter.ends_with("&&");
                    const bool isLvalueReference = parameter.ends_with("&") && !isRvalueReference;
                    const std::string referent = functionPointer
                        ? CxxFunctionPointerReferentParameter(parameter)
                        : (rvalueReference ? isRvalueReference : isLvalueReference)
                            ? StripCxxRefAndCv(parameter) : std::string();
                    if (!referent.empty() && SqueezeCxxSpelling(referent)
                        == SqueezeCxxSpelling(spelling)) return true;
                }
                return false;
            };
            auto hasSelectedExactReferenceParameter = [&](size_t index,
                                                          const std::string& spelling,
                                                          bool functionPointer = false,
                                                          bool rvalueReference = false) {
                auto fallback = [&] {
                    bool selectedReference = false;
                    if (!functionPointer
                        && CxxConstructorThunkParameterIsReference(
                            construction.RareFields.get().CxxDirectConstructionType,
                            construction.RareFields.get().CxxDirectConstructionArguments,
                            index, rvalueReference, selectedReference))
                        return selectedReference;
                    return hasExactReferenceParameter(index, spelling, functionPointer,
                                                      rvalueReference);
                };
                const auto* classInfo = GetCxxClassInfoWithConstructors(
                    construction.RareFields.get().CxxDirectConstructionType);
                auto record = cxxRecordEntries_.find(construction.RareFields.get().CxxDirectConstructionType);
                if (classInfo == nullptr || classInfo->hasCtorTemplate
                    || record == cxxRecordEntries_.end() || !record->second.ctorTemplates.empty())
                    return fallback();
                for (const auto& member : Pin(record->second.members))
                    if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                        && (member.variadic || member.requiresConstructorWrapper))
                        return fallback();
                std::vector<TypeAndValue> argumentTypes;
                std::vector<NamedVariable> argumentVars;
                for (const NamedVariable& argument : construction.RareFields.get().CxxDirectConstructionArguments)
                {
                    TypeAndValue type = argument.TypeAndValue;
                    std::string typeName = cflatTypeOf(argument);
                    int pointerDepth = 0;
                    while (!typeName.empty() && typeName.back() == '*')
                    {
                        typeName.pop_back();
                        ++pointerDepth;
                    }
                    if (type.TypeName.empty()) type.TypeName = typeName;
                    if (pointerDepth > 0)
                    {
                        type.Pointer = true;
                        type.ElemPointer = pointerDepth > 1;
                        type.PointerDepth = pointerDepth;
                    }
                    NamedVariable selectedArgument = argument;
                    selectedArgument.TypeAndValue = type;
                    argumentTypes.push_back(type);
                    argumentVars.push_back(std::move(selectedArgument));
                }
                std::string why;
                const auto* selectedCtor = SelectCxxConstructorListed(
                    construction.RareFields.get().CxxDirectConstructionType, argumentTypes, why,
                    /*allowNumericConversions*/ true, &argumentVars, /*allowExplicit*/ true);
                if (selectedCtor == nullptr && !functionPointer)
                {
                    bool selectedReference = false;
                    if (CxxConstructorThunkParameterIsReference(
                            construction.RareFields.get().CxxDirectConstructionType,
                            construction.RareFields.get().CxxDirectConstructionArguments,
                            index, rvalueReference, selectedReference, /*forceClangPick*/ true))
                        return selectedReference;
                    return hasExactReferenceParameter(index, spelling, functionPointer,
                                                      rvalueReference);
                }
                if (selectedCtor == nullptr || index + 1 >= selectedCtor->params.size())
                    return fallback();
                const TypeAndValue& selectedParam = selectedCtor->params[index + 1];
                const bool selectedReference = rvalueReference
                    ? selectedParam.IsRvalueRef
                    : selectedParam.IsAlias || selectedParam.CxxConstRef()
                        || selectedParam.IsRvalueRef;
                if (!selectedReference)
                    return false;
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                        || member.linkageName != selectedCtor->linkageName
                        || index + 1 >= member.paramTypes.size())
                        continue;
                    const std::string& parameter = member.paramTypes[index + 1];
                    const bool isRvalueReference = parameter.ends_with("&&");
                    const bool isLvalueReference = parameter.ends_with("&") && !isRvalueReference;
                    const std::string referent = functionPointer
                        ? CxxFunctionPointerReferentParameter(parameter)
                        : (rvalueReference ? isRvalueReference : isLvalueReference)
                            ? StripCxxRefAndCv(parameter) : std::string();
                    return !referent.empty() && SqueezeCxxSpelling(referent)
                        == SqueezeCxxSpelling(spelling);
                }
                return fallback();
            };
            for (size_t ctorArgIndex = 0;
                 ctorArgIndex < construction.RareFields.get().CxxDirectConstructionArguments.size();
                 ++ctorArgIndex)
            {
                NamedVariable& argument =
                    construction.RareFields.mut().CxxDirectConstructionArguments[ctorArgIndex];
                std::string child;
                if (argument.IsCxxDirectConstruction)
                {
                    if (!self(argument, self, child)) return false;
                }
                else
                {
                    std::string spelling;
                    const std::string type = cflatTypeOf(argument);
                    if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(argument.Storage);
                        unnamedEnum != nullptr)
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        parameterSpellings.push_back("decltype(" + *unnamedEnum + ")");
                        constructorArguments.push_back(parameter);
                        continue;
                    }
                    if (const std::string unnamedEnumType =
                            CxxUnnamedEnumArgumentTypeSpelling(argument);
                        !unnamedEnumType.empty())
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        std::string spelling = unnamedEnumType;
                        if (!argument.IsRvalue && argument.TypeAndValue.IsConstObject())
                            spelling = "const " + spelling;
                        if (IsProvenCxxScalarLvalue(argument)) spelling += " &";
                        parameterSpellings.push_back(std::move(spelling));
                        constructorArguments.push_back(parameter);
                        continue;
                    }
                    if (IsCxxNullTypedArgument(argument))
                    {
                        parameterSpellings.push_back("std::nullptr_t");
                        ++flatParameterIndex;
                        constructorArguments.push_back("nullptr");
                        continue;
                    }
                    TypeAndValue functionType = argument.TypeAndValue;
                    if (IsCxxFunctionDesignatorArgument(argument))
                        if (auto* fn = llvm::dyn_cast<llvm::Function>(
                                argument.Primary->stripPointerCasts()))
                            if (const FunctionSymbol* symbol = FindSymbolForFunction(fn))
                                functionType = FuncPtrSigOfSymbol(*symbol);
                    if (type == "__c_fn_ptr") functionType.TypeName = type;
                    if (!argument.RareFields.get().CxxClosureSignature.empty())
                    {
                        const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                        parameterSpellings.push_back("void *");
                        child = CxxClosureCallArgument(argument, parameter);
                        closureArgument = true;
                    }
                    else if (CxxThinFunctionPointerSpelling(functionType, spelling))
                    {
                        const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                        if (IsCxxFunctionDesignatorArgument(argument))
                        {
                            parameterSpellings.push_back(spelling);
                            child = "(*" + parameter + ")";
                        }
                        else if (IsProvenCxxScalarLvalue(argument, true)
                                 && argument.Storage != nullptr)
                        {
                            // Keep a named function pointer an lvalue so clang ranks every ctor
                            // against its source category, including by-value and bool overloads.
                            parameterSpellings.push_back("void *");
                            constructionFunctionPointerSlots.emplace_back(
                                parameterSpellings.size() - 1, functionType);
                            argument.Primary = argument.Storage;
                            const std::string cv = CxxConstReceiverKind(argument) != 0
                                ? " const" : "";
                            child = "*static_cast<" + spelling + cv + " *>(" + parameter + ")";
                        }
                        else if (IsCxxRvalueReferenceArgument(argument)
                                 && argument.Storage != nullptr)
                        {
                            // Keep xvalue category and top-level const for clang's overload set.
                            parameterSpellings.push_back("void *");
                            constructionFunctionPointerSlots.emplace_back(
                                parameterSpellings.size() - 1, functionType);
                            argument.Primary = argument.Storage;
                            const std::string cv = CxxConstReceiverKind(argument) != 0
                                ? " const" : "";
                            child = "static_cast<" + spelling + cv + " &&>(*static_cast<"
                                + spelling + cv + " *>(" + parameter + "))";
                        }
                        else
                        {
                            // By value: the snapshot the wrapper took is the argument.
                            parameterSpellings.push_back(spelling);
                            child = "static_cast<" + spelling + " &&>(" + parameter + ")";
                        }
                    }
                    else
                    {
                        if (type.empty() || !cxxTemplateArgumentSpelling(type, spelling)) return false;
                        const bool classValue = !argument.TypeAndValue.Pointer
                            && IsCxxRecord(argument.TypeAndValue.TypeName);
                        const bool lvalue = classValue ? !IsCxxRvalueReferenceArgument(argument)
                            : IsProvenCxxScalarLvalue(argument);
                        const bool constObject = CxxConstReceiverKind(argument) != 0;
                        std::string parameterSpelling = constObject ? "const " + spelling : spelling;
                        if (classValue) parameterSpelling += lvalue ? " &" : " &&";
                        else if (lvalue && hasSelectedExactReferenceParameter(ctorArgIndex, spelling))
                            parameterSpelling += " &";
                        parameterSpellings.push_back(std::move(parameterSpelling));
                        const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                        child = lvalue ? parameter
                            : "static_cast<" + spelling + " &&>(" + parameter + ")";
                    }
                }
                constructorArguments.push_back(std::move(child));
            }
            if (!error.empty()) return false;
            const char* open = !construction.CxxDirectConstructionUsesBraces ? "("
                : construction.CxxDirectConstructionListInit ? "{" : "({";
            const char* close = !construction.CxxDirectConstructionUsesBraces ? ")"
                : construction.CxxDirectConstructionListInit ? "}" : "})";
            expression = typeSpelling + open;
            for (size_t i = 0; i < constructorArguments.size(); ++i)
                expression += (i == 0 ? "" : ", ") + constructorArguments[i];
            expression += close;
            return true;
        };
        for (size_t i = selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember ? 1u : 0u;
             i < arguments.size(); ++i)
        {
            NamedVariable& arg = arguments[i];
            const size_t declaredIndex = i - (selected->kind
                == cflat_cinterop::RawFunctionTemplate::InstanceMember ? 1u : 0u);
            bool anyLvalueReference = false, allLvalueReference = true, anyReference = false;
            bool anyPointerConstRef = false, allPointerConstRef = true;
            bool anyRvalueReference = false;
            size_t fittingCount = 0;
            bool boundCxxSibling = false;
            if (auto bound = functionTable.find(functionName); bound != functionTable.end())
                for (const auto& symbol : bound->second)
                {
                    if (!symbol.IsCxx || symbol.UniqueName.starts_with("__cflat_tpl_")
                        || symbol.Parameters.size() != arguments.size())
                        continue;
                    boundCxxSibling = true;
                }
            fittingTemplates([&](const cflat_cinterop::RawFunctionTemplate& c) {
                ++fittingCount;
                const std::string* type = templateParameterAt(c, declaredIndex);
                const bool lvalueReference = type != nullptr && nonConstLvalueReference(*type);
                anyLvalueReference = anyLvalueReference || lvalueReference;
                allLvalueReference = allLvalueReference && lvalueReference;
                anyReference = anyReference || (type != nullptr && isReference(*type));
                anyRvalueReference = anyRvalueReference || (type != nullptr && type->ends_with("&&"));
                const bool pointerConstRef = type != nullptr && IsCxxConstRefToPointerSpelling(*type);
                anyPointerConstRef = anyPointerConstRef || pointerConstRef;
                allPointerConstRef = allPointerConstRef && pointerConstRef;
            });
            const bool stringLiteral = [&] {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                return constant != nullptr && IsStringLiteralConstant(constant);
            }();
            const std::string stringLiteralArray =
                cxxStringLiteralArrayForArgument(arg, flatParameterIndex);
            const bool stringLiteralArgument = stringLiteral || !stringLiteralArray.empty();
            // A class keeps its storage-based category; a scalar needs positive lvalue proof.
            const bool decayedArray = IsCxxFixedArrayArgument(arg);
            const bool classArgument = !arg.TypeAndValue.Pointer && !decayedArray
                && IsCxxRecord(arg.TypeAndValue.TypeName);
            const bool provenArrayLvalue = decayedArray && !arg.IsExplicitMove
                && !arg.IsRvalue && !arg.TypeAndValue.IsRvalueRef
                && ((arg.CxxLvalueKind == 1 && arg.Storage != nullptr)
                    || (arg.CxxLvalueKind == 2 && arg.TypeAndValue.IsAlias));
            size_t forwardingIndex = declaredIndex;
            if (selected->hasParameterPack && !selected->parameterTypes.empty()
                && forwardingIndex >= selected->parameterTypes.size() - 1)
                forwardingIndex = selected->parameterTypes.size() - 1;
            const bool forwardingPosition = forwardingIndex
                < selected->forwardingReferenceParameters.size()
                && selected->forwardingReferenceParameters[forwardingIndex] != 0;
            // A named bitfield is an addressless lvalue: a `U&&` / `U&` deduces `T&` and the binding
            // is refused if selected; a const reference or a value parameter copies it as a prvalue.
            // A `const U&` declared parameter copies the bit-field (its spelling is const).
            const bool bitfieldConstDeclared = forwardingIndex < selected->parameterTypes.size()
                && (CxxSpellingCv(selected->parameterTypes[forwardingIndex]) & 1) != 0;
            const bool bitfieldLvalue = !classArgument
                && (arg.IsBitfieldLvalue || arg.RarePtrs.get().BitfieldStorage != nullptr)
                && arg.CxxLvalueKind == 1 && !arg.IsExplicitMove && !bitfieldConstDeclared
                && (forwardingPosition || anyLvalueReference);
            // A wrapped CFlat closure variable is its own caller-frame slot: an lvalue.
            const bool provenLvalue = (!arg.RareFields.get().CxxClosureSignature.empty() ? arg.CxxClosureBorrowed
                : decayedArray ? provenArrayLvalue
                : classArgument ? !IsCxxRvalueReferenceArgument(arg)
                : (IsProvenCxxScalarLvalue(arg) && !arg.IsBitfieldLvalue) || bitfieldLvalue)
                && !cxxCharPointerJoinHasMixedPointeeConst(arg);
            // Any reference (`const T&` included) binds the CALLER's object: a returned
            // reference then aliases it, never a wrapper copy.
            const bool bindsCallerLvalue = (anyReference || uniqueRegistration)
                && !braceForArgument(i)
                && !stringLiteralArgument && provenLvalue;
            // Read before the rvalue marking below drops the storage that identifies it.
            const std::string unnamedEnumValueType = classArgument ? std::string()
                : CxxUnnamedEnumValueSpelling(arg);
            const std::string unnamedEnumType = classArgument ? std::string()
                : CxxUnnamedEnumArgumentTypeSpelling(arg);
            /*
             * A scalar without lvalue proof IS an rvalue at a reference position: say so on the
             * argument, so overload matching and the call never take a source variable's address.
             */
            if (!classArgument && (!arg.TypeAndValue.Pointer || anyReference) && !provenLvalue
                && !braceForArgument(i) && !stringLiteralArgument
                && (anyReference || forwardingPosition || uniqueRegistration))
            {
                if (arg.TypeAndValue.Pointer && IsCxxMovedScalarObject(arg)
                    && CxxPointerObjectIsConst(arg, arg.Storage))
                    arg.IsTopLevelConst = true;
                // A lone template uses this source for the existing const-drop diagnostic.
                if (arg.TypeAndValue.Pointer && !forwardingPosition && fittingCount == 1
                    && !boundCxxSibling && IsCxxMovedScalarObject(arg))
                    arguments[i].RarePtrs.assign(&LLVMBackend::NamedVariableRarePointers::CxxMovedPointerObject, arg.Storage);
                arguments[i].IsRvalue = true;
                arguments[i].IsBitfieldLvalue = false; // a copied bit-field is a prvalue
                // `move p` into `&&` keeps its object: the T*&& lowering takes the value and retires an owner.
                if (!arg.IsExplicitMove || !arg.TypeAndValue.Pointer || !(forwardingPosition || anyRvalueReference))
                {
                    arguments[i].Storage = nullptr;
                    arguments[i].CallerName.clear();
                }
            }
            /*
             * A scalar lvalue whose C++ identity lowers to its own machine type (`auto a =
             * sizeof(int)`, an i64 slot that C++ sees as `unsigned long`) IS that object, so a
             * reference deduced as the identity binds the caller's slot under the identity name.
             */
            if (provenLvalue && !classArgument && !decayedArray && !arg.TypeAndValue.Pointer
                && (anyReference || forwardingPosition) && !braceForArgument(i))
                if (std::string arith = CxxArithIdentityForArgument(arg, arg.BaseType);
                    !arith.empty() && arith != arg.TypeAndValue.TypeName
                    && ResolveEnumTypeName(arg.TypeAndValue.TypeName).empty())
                {
                    if (!arguments[i].TypeAndValue.TypeName.empty())
                        arguments[i].TypeAndValue.TypeName = arith;
                    arguments[i].InferSourceTypeName = arith;
                }
            // A folded C++ const global is read as its value; a reference binds the global's own object.
            if (bindsCallerLvalue && !classArgument && arguments[i].Storage == nullptr
                && IsCxxFoldedConstObject(arg))
                arguments[i].Storage = CxxFoldedObjectStorage(arg.RarePtrs.get().CxxFoldedConstGlobal);
            // A proven lvalue with no recorded slot (`ref()` of a `T&` result): the loaded address.
            if (bindsCallerLvalue && !classArgument && arguments[i].Storage == nullptr)
                if (auto* load = llvm::dyn_cast_or_null<llvm::LoadInst>(arg.Primary))
                    arguments[i].Storage = load->getPointerOperand();
            categorySensitive = categorySensitive
                || (!classArgument
                    && (anyReference || forwardingPosition || uniqueRegistration));
            /*
             * C++ refuses a temporary for a non-const lvalue reference, exactly as the non-template
             * form does. Only when EVERY candidate template demands one and no bound non-template
             * overload of the name could take the value instead.
             */
            if (anyLvalueReference && allLvalueReference && !braceForArgument(i)
                && !stringLiteralArgument && !provenLvalue)
            {
                bool nonTemplateSibling = false;
                if (auto bound = functionTable.find(functionName); bound != functionTable.end())
                    for (const auto& symbol : bound->second)
                        nonTemplateSibling = nonTemplateSibling
                            || (symbol.IsCxx && !symbol.UniqueName.starts_with("__cflat_tpl_"));
                if (!nonTemplateSibling)
                {
                    const auto& names = selected->parameterNames;
                    const std::string parameterName = names.empty() ? std::string("argument")
                        : declaredIndex < names.size() && !names[declaredIndex].empty()
                            ? names[declaredIndex]
                            : declaredIndex >= names.size() && !names.back().empty()
                                ? names.back() : std::string("argument");
                    // An assignment argument never gets here: DiagnoseAssignmentArguments refuses it
                    // at the call site for every callee (ruling 2026-09-27).
                    if (arg.TypeAndValue.Pointer
                        || (arg.BaseType != nullptr && arg.BaseType->isPointerTy()))
                        error = std::format("the parameter '{}' of '{}' is a non-const reference to a pointer and "
                            "cannot bind a pointer rvalue (it is a non-const lvalue reference and cannot bind an rvalue); "
                            "pass an lvalue", parameterName, lookupName);
                    else
                        error = std::format(
                            "parameter '{}' of '{}' is a non-const lvalue reference and cannot bind an "
                            "rvalue; pass an lvalue", parameterName, lookupName);
                    return false;
                }
            }
            if (const auto* brace = braceForArgument(i))
            {
                const std::string* rawParameter = templateParameterAt(*selected, declaredIndex);
                if (rawParameter != nullptr
                    && rawParameter->find("initializer_list") != std::string::npos
                    && !brace->elements.empty())
                {
                    const bool classElements = brace->hasCxxClassElements
                        && !brace->hasMixedElements && !brace->cxxElementType.empty();
                    const std::string rawElement = CxxBraceTargetElementSpelling(*rawParameter);
                    std::string rawElementSpelling;
                    const bool dependentElement = !rawElement.empty()
                        && !CxxTemplateArgSpellingForCflatType(rawElement, rawElementSpelling);
                    const std::string firstBraceIdentity = brace->elements.empty()
                        ? std::string() : CxxBraceElementIdentity(brace->elements.front());
                    const bool homogeneousScalarElements = !classElements
                        && !firstBraceIdentity.empty()
                        && std::all_of(brace->elements.begin(), brace->elements.end(), [&](const auto& item) {
                            return CxxBraceElementIdentity(item) == firstBraceIdentity;
                        });
                    std::string element;
                    if (classElements)
                    {
                        if (!CxxSpellingForCflatType(brace->cxxElementType, element))
                            return noMatch("a C++ brace-list class element has no C++ spelling");
                    }
                    else if (explicitArgs.size() == 1 && selected->typeParameterCount == 1
                        && (selected->templateParameterKinds.empty()
                            || selected->templateParameterKinds == "T")
                        && dependentElement
                        && homogeneousScalarElements
                        && !explicitArgs.front().starts_with("#"))
                    {
                        if (!CxxTemplateArgSpellingForCflatType(explicitArgs.front(), element))
                            return noMatch("an explicit type argument cannot be spelled in C++");
                    }
                    else element = braceElementSpelling(*brace, {});
                    if (element.empty())
                        return noMatch("brace arguments must contain scalar values of one type");
                    if (!classElements
                        && !CheckCxxBraceNarrowing(*brace, element, lookupName, "parameter", error))
                        return false;
                    const size_t dataIndex = flatParameterIndex++;
                    const std::string il = "__cflat_tpl_il_" + std::to_string(i);
                    const std::string listType = "std::initializer_list<" + element + ">";
                    parameterSpellings.push_back("const " + element + " *");
                    wrapperBodyPrefix += CxxInitializerListOverStorage(
                        listType, il, "p" + std::to_string(dataIndex), brace->elements.size());
                    callArguments.push_back(listType + "(" + il + ")");
                    if (classElements)
                        classBackedParams[brace->argumentIndex] = {
                            dataIndex, brace->cxxElementType };
                    else scalarBackedParams[brace->argumentIndex] = { dataIndex, element };
                    wrapperNeedsInitializerList = true;
                    continue;
                }
                std::string braceType = braceElementSpelling(*brace, {});
                if (brace->elements.empty())
                {
                    callArguments.push_back("{}");
                    continue;
                }
                if (braceType.empty()) return noMatch("brace arguments must contain scalar values of one type");
                // CREFID: the aggregate this list initializes - the parameter's own type, or an
                // explicit type argument naming the parameter's template parameter.
                std::string braceAggregate = rawParameter != nullptr ? StripCxxRefAndCv(*rawParameter)
                                                                     : std::string();
                for (size_t k = 0; k < selected->typeParameterNames.size() && !braceAggregate.empty(); ++k)
                    if (selected->typeParameterNames[k] == braceAggregate)
                    {
                        std::string explicitSpelling;
                        braceAggregate = k < explicitArgs.size() && !explicitArgs[k].starts_with("#")
                                && CxxTemplateArgSpellingForCflatType(explicitArgs[k], explicitSpelling)
                            ? explicitSpelling : std::string();
                        break;
                    }
                std::string braceCall = "{";
                for (size_t element = 0; element < brace->elements.size(); ++element)
                {
                    if (element != 0) braceCall += ", ";
                    const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                    parameterSpellings.push_back(CxxBraceElementParameterSpelling(
                        brace->elements[element], braceType, braceAggregate, element));
                    braceCall += parameter;
                }
                braceCall += "}";
                callArguments.push_back(std::move(braceCall));
                continue;
            }
            std::string literalSpelling;
            const bool inlineStringLiteral = CxxStringLiteralSpelling(arg, literalSpelling);
            std::string spelling;
            if (!arg.RareFields.get().CxxClosureSignature.empty())
            {
                // A CFlat closure: F deduces to the owning __cflat_closure<> prvalue.
                parameterSpellings.push_back("void *");
                arg.RareFields.mut().CxxClosureParam = "p" + std::to_string(flatParameterIndex++);
                callArguments.push_back(CxxClosureCallArgument(arg, arg.RareFields.get().CxxClosureParam));
                closureArgument = true;
                continue;
            }
            std::string cflatType = cflatTypeOf(arg);
            if (cflatType.empty()) return noMatch("an argument type cannot be spelled in C++");
            // The null type crosses by value (every value is the same null) and reaches C++ in
            // its own category, so `T` and `T&&` both deduce std::nullptr_t as clang does.
            if (cflatType == "std.nullptr_t")
            {
                parameterSpellings.push_back("decltype(nullptr)");
                const std::string parameter = "p" + std::to_string(flatParameterIndex++);
                callArguments.push_back(provenLvalue
                    ? parameter : "static_cast<decltype(nullptr) &&>(" + parameter + ")");
                continue;
            }
            /*
             * A literal at `const char *const &` binds its decayed pointer temporary, which C++
             * keeps until the CALLER's full-expression ends: the caller materializes that slot.
             * Only when EVERY candidate (non-templates too) takes that; a mixed set is resolved
             * by clang over the literal's array and re-spelled after (literalArrayParams).
             */
            if (stringLiteralArgument && anyPointerConstRef && allPointerConstRef
                && CxxNonTemplateOverloadsTakePointerConstRef(lookupName, {},
                                                              arguments.size() - (i - declaredIndex),
                                                              declaredIndex)
                && (declaredIndex == i
                    || CxxNonTemplateOverloadsTakePointerConstRef(functionName, ownerType,
                                                                  arguments.size(), i)))
            {
                parameterSpellings.push_back("const char *const &");
                callArguments.push_back("p" + std::to_string(flatParameterIndex++));
                literalArrayArgument = true;
                continue;
            }
            if (!stringLiteralArray.empty())
            {
                literalArrayParams.push_back(parameterSpellings.size());
                parameterSpellings.push_back("const char *");
                callArguments.push_back(stringLiteralArray);
                ++flatParameterIndex;
                literalArrayArgument = true;
                if (inlineStringLiteral)
                    literalCallArguments.emplace_back(callArguments.size() - 1,
                                                      std::move(literalSpelling));
                continue;
            }
            if ((arg.TypeAndValue.TypeName == "char" && arg.TypeAndValue.Pointer && arg.IsRvalue)
                || stringLiteral)
                spelling = "const char *";
            else if (CxxThinFunctionPointerSpelling(cflatType == "__c_fn_ptr"
                         ? [&] { TypeAndValue t = arg.TypeAndValue; t.TypeName = cflatType; return t; }()
                         : arg.TypeAndValue, spelling))
            {
                const size_t parameterIndex = flatParameterIndex++;
                const std::string parameter = "p" + std::to_string(parameterIndex);
                if (IsCxxFunctionDesignatorArgument(arg))
                {
                    parameterSpellings.push_back(spelling);
                    callArguments.push_back("(*" + parameter + ")");
                }
                else
                {
                    parameterSpellings.push_back("void *");
                    llvm::Type* pointerType = arg.BaseType != nullptr
                        ? arg.BaseType : GetType(arg.TypeAndValue);
                    if (pointerType == nullptr || !pointerType->isPointerTy())
                        return noMatch("a function-pointer slot has no pointer type");
                    llvm::Value* slot = arg.Storage;
                    if (slot == nullptr)
                    {
                        slot = AllocaAtEntry(pointerType, nullptr, "cxx.fptr.forward");
                        llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                        builder->CreateStore(value, slot);
                        arg.Storage = slot;
                    }
                    arg.Primary = slot;
                    functionPointerCallerSlots.emplace_back(parameterIndex, i);
                    const std::string referent = "*static_cast<" + spelling + " *>(" + parameter + ")";
                    callArguments.push_back(arg.IsRvalue
                        ? "static_cast<" + spelling + " &&>(" + referent + ")" : referent);
                }
                // A `const T*` callback parameter is invisible to CFlat's signature too.
                cvSpelled = cvSpelled || spelling.find("const ") != std::string::npos;
                continue;
            }
            else if (!unnamedEnumType.empty())
                spelling = unnamedEnumType;
            else if (!cxxTemplateArgumentSpelling(cflatType, spelling))
                return noMatch("an argument type cannot be spelled in C++");
            // A volatile class lvalue keeps its volatile in the wrapper, so clang ranks the template
            // against the same cv as the source site (a plain reference overload must not win).
            if (classArgument && (CxxReceiverCv(arg) & 2) != 0) PrependCv(spelling, "volatile ");
            if (!unnamedEnumType.empty() && !arg.IsRvalue
                && arg.TypeAndValue.IsConstObject() && !spelling.starts_with("const "))
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            else if (arg.TypeAndValue.CxxConstRef() && !arg.TypeAndValue.Pointer
                && !arg.TypeAndValue.IsCxxRefToPointer)
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            // Preserve top-level const on both class lvalues and by-value prvalues.
            else if ((classArgument || decayedArray) && CxxConstReceiverKind(arg) != 0)
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            // A const scalar lvalue at a reference position keeps its const: a non-template `const T&` ties it.
            else if (!arg.TypeAndValue.Pointer && !classArgument && provenLvalue
                     && (forwardingPosition || anyReference) && arg.TypeAndValue.IsConstObject()
                     && !spelling.starts_with("const "))
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            // A const scalar xvalue (`move c`) keeps its const: `T&&` then deduces `const T` and ties a
            // non-template `const T&&`, where a bare `T&&` would bind the non-template's `int&&` instead.
            else if (!arg.TypeAndValue.Pointer && !classArgument && arg.IsExplicitMove
                     && (forwardingPosition || anyReference) && arg.TypeAndValue.IsConstObject()
                     && !spelling.starts_with("const "))
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            else if ((arg.TypeAndValue.PointeeConstBit() && arg.TypeAndValue.Pointer
                      || cxxCharPointerJoinIsConst(arg))
                     && !arg.TypeAndValue.IsFunctionPointer && spelling.ends_with("*")
                     && !spelling.starts_with("const "))
            {
                spelling = "const " + spelling;
                cvSpelled = true;
            }
            // Inner const levels stay in the probe (`int* const*` is not `int**`); volatile keeps the
            // call-site diagnostic (VOLTPL), so only a const level selects this spelling.
            if (arg.TypeAndValue.Pointer && !arg.TypeAndValue.IsFunctionPointer
                && arg.TypeAndValue.ValuePointerDepth() >= 2
                && (arg.TypeAndValue.PointeeConstMask() & ~1u) != 0)
            {
                // Base from the CFlat type name, the same name the spelling above is built from.
                std::string base = cflatType;
                while (!base.empty() && (base.back() == '*' || base.back() == ' ')) base.pop_back();
                TypeAndValue written = arg.TypeAndValue;
                written.TypeName = base;
                std::string writtenSpelling;
                if (!base.empty() && CxxPointerTypeSpelling(written, writtenSpelling))
                {
                    spelling = writtenSpelling;
                    cvSpelled = cvSpelled || spelling.find("const ") != std::string::npos;
                }
            }
            // A C++ `volatile T*` result deduces `U = volatile T` at `U*`, as clang does from the source.
            if (arg.TypeAndValue.Pointer && arg.TypeAndValue.IsCxxPointeeVolatile
                && !arg.TypeAndValue.IsFunctionPointer && arg.TypeAndValue.ValuePointerDepth() == 1
                && spelling.ends_with("*"))
                PrependCv(spelling, "volatile ");
            llvm::Value* movedPointerObject = arg.RarePtrs.get().CxxMovedPointerObject != nullptr
                ? arg.RarePtrs.get().CxxMovedPointerObject
                : arg.Storage != nullptr && IsCxxMovedScalarObject(arg) ? arg.Storage
                : arg.IsExplicitMove ? arg.RarePtrs.get().MoveSourceStorage : nullptr;
            const bool pointerObjectConst = arg.TypeAndValue.CxxTopLevelConst || arg.IsTopLevelConst
                || (provenLvalue && arg.Storage != nullptr
                    && CxxPointerObjectIsConst(arg, arg.Storage))
                || (movedPointerObject != nullptr
                    && CxxPointerObjectIsConst(arg, movedPointerObject));
            const bool pointerObjectVolatile = arg.TypeAndValue.CxxTopLevelVolatile;
            const std::string* cvPattern = templateParameterAt(*selected, declaredIndex);
            // A whole-object reference deduces top-level cv; overload sets also need the source cv.
            const bool cvIsDeductedOnWholeObject = explicitArgs.empty() && cvPattern != nullptr
                && cvPattern->find('&') != std::string::npos
                && cvPattern->find('*') == std::string::npos;
            const bool loneTemplateSpelling = fittingCount == 1
                && !boundCxxSibling && !forwardingPosition;
            const bool preservePointerObjectCv = !loneTemplateSpelling || cvIsDeductedOnWholeObject;
            if (arg.TypeAndValue.Pointer && !arg.TypeAndValue.IsFunctionPointer
                && preservePointerObjectCv
                && (pointerObjectConst || pointerObjectVolatile))
            {
                const size_t star = spelling.rfind('*');
                if (star != std::string::npos)
                {
                    std::string pointerObjectCv;
                    if (pointerObjectConst && spelling.find("const", star) == std::string::npos)
                        pointerObjectCv += " const";
                    if (pointerObjectVolatile && spelling.find("volatile", star) == std::string::npos)
                        pointerObjectCv += " volatile";
                    if (!pointerObjectCv.empty()) spelling.insert(star + 1, pointerObjectCv);
                    cvSpelled = true;
                }
            }
            const bool classRvalue = classArgument && arg.IsRvalue;
            if (classRvalue && arg.IsCxxDirectConstruction)
            {
                std::string construction;
                if (!appendDirectConstruction(arg, appendDirectConstruction, construction))
                {
                    if (!error.empty()) return false;
                    return noMatch("a direct C++ construction argument cannot be forwarded");
                }
                callArguments.push_back(std::move(construction));
                continue;
            }
            /*
             * The wrapper takes the first-element pointer and rebuilds the caller's array lvalue,
             * so C++ deduces `T&` / `T(&)[N]` as the array and a by-value `T` decays on its own.
             */
            if (decayedArray && spelling.ends_with("*"))
            {
                uint64_t extent = arg.TypeAndValue.ConstArraySize;
                size_t innerDimensionStart = 0;
                if (extent == 0)
                {
                    if (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(arg.BaseType))
                        extent = array->getNumElements();
                    else if (!arg.TypeAndValue.Rare.get().ConstInnerDimensions.empty())
                    {
                        // An indexed row carries its remaining extent as the first inner dimension.
                        extent = arg.TypeAndValue.Rare.get().ConstInnerDimensions.front();
                        innerDimensionStart = 1;
                    }
                }
                if (extent != 0)
                {
                    std::string element = spelling.substr(0, spelling.size() - 1);
                    while (!element.empty() && element.back() == ' ') element.pop_back();
                    std::string extents = std::format("[{}]", extent);
                    for (size_t dimension = innerDimensionStart;
                         dimension < arg.TypeAndValue.Rare.get().ConstInnerDimensions.size(); ++dimension)
                        extents += std::format("[{}]", arg.TypeAndValue.Rare.get().ConstInnerDimensions[dimension]);
                    parameterSpellings.push_back(spelling);
                    callArguments.push_back(std::format("(*reinterpret_cast<{} (*){}>(p{}))",
                                                        element, extents, flatParameterIndex++));
                    continue;
                }
            }
            size_t templateParameterIndex = i - (selected->kind
                == cflat_cinterop::RawFunctionTemplate::InstanceMember ? 1u : 0u);
            if (selected->hasParameterPack && !selected->parameterTypes.empty()
                && templateParameterIndex >= selected->parameterTypes.size() - 1)
                templateParameterIndex = selected->parameterTypes.size() - 1;
            const bool forwardingReference = templateParameterIndex
                < selected->forwardingReferenceParameters.size()
                && selected->forwardingReferenceParameters[templateParameterIndex] != 0;
            const bool cxxRvalue = !provenLvalue;
            if (forwardingReference)
            {
                if (cxxRvalue) spelling += " &&";
                else spelling += " &";
            }
            else if (classRvalue) spelling += " &&";
            // `move x` of a class beside a reference overload is an xvalue: a `W<T>&&` must bind it.
            else if (classArgument && arg.IsExplicitMove && anyReference && !forwardingReference)
                spelling += " &&";
            if (!forwardingReference && classArgument
                     && arg.Storage != nullptr && !arg.IsRvalue
                     && !(arg.IsExplicitMove && anyReference))
                spelling += " &";
            // A non-const lvalue reference binds the CALLER's object, not a wrapper copy.
            else if (!forwardingReference && bindsCallerLvalue) spelling += " &";
            /*
             * A scalar temporary at a reference position lives in the CALLER's frame, as C++'s
             * full-expression temporary does, so a returned `const T&` never points into the
             * wrapper frame.
             */
            else if (!forwardingReference && anyReference && !classArgument && !provenLvalue
                     && !stringLiteralArgument && spelling != "const char *")
                spelling += " &&";
            /* A pointer-valued join uses a named pointer for `const U&`, preserving its ranking. */
            else if (!forwardingReference && anyReference && !classArgument && !provenLvalue
                     && !anyLvalueReference && !JoinIsCharPointer(arg.Primary))
                spelling += " &";
            const std::string valueSpelling = spelling.ends_with(" &&")
                ? spelling.substr(0, spelling.size() - 3) : spelling;
            parameterSpellings.push_back(std::move(spelling));
            const std::string parameter = "p" + std::to_string(flatParameterIndex++);
            const bool packArgument = selected->hasParameterPack && i >= selected->minArity;
            if (forwardingReference && cxxRvalue)
                callArguments.push_back("static_cast<" + valueSpelling + "&&>(" + parameter + ")");
            else if (packArgument && cxxRvalue)
            {
                std::string packSpelling = valueSpelling;
                if (packSpelling.ends_with(" &")) packSpelling.resize(packSpelling.size() - 2);
                callArguments.push_back("static_cast<" + packSpelling + "&&>(" + parameter + ")");
            }
            else if (classRvalue)
                callArguments.push_back("static_cast<" + valueSpelling + "&&>(" + parameter + ")");
            // A temporary reaches C++ as an rvalue, so a `const U&` or non-template sibling wins.
            else if ((anyLvalueReference || uniqueRegistration
                      || parameterSpellings.back().ends_with(" &&"))
                     && !bindsCallerLvalue && !stringLiteralArgument && !braceForArgument(i))
                callArguments.push_back("static_cast<" + valueSpelling + "&&>(" + parameter + ")");
            else
                callArguments.push_back(parameter);
            // An unnamed-enum rvalue deduces the enum type in C++, not the int CFlat holds it as.
            if (!unnamedEnumValueType.empty())
                callArguments.back() = "static_cast<" + unnamedEnumValueType + ">("
                    + callArguments.back() + ")";
            if (inlineStringLiteral)
                literalCallArguments.emplace_back(callArguments.size() - 1,
                                                  std::move(literalSpelling));
            else if (IsNullPointerConstantArgument(arg, true))
            {
                const std::string& identity = arg.IsCxxMacroGlobal
                    ? arg.TypeAndValue.TypeName : arg.LiteralIdentity.get();
                if (std::string zero = CxxZeroLiteralSpelling(identity); !zero.empty())
                    literalCallArguments.emplace_back(callArguments.size() - 1, std::move(zero));
            }
        }

        std::vector<std::string> cxxExplicitArgs;
        for (const std::string& typeArg : explicitArgs)
        {
            // A non-type argument is already an integer constant: spell it literally.
            if (isValueArg(typeArg))
            {
                cxxExplicitArgs.push_back(typeArg.substr(1));
                continue;
            }
            std::string spelling;
            // `const T` (an operator template's `U*` deduced from a const pointee) spells T, then const.
            const bool constArg = typeArg.starts_with("const ");
            if (!CxxTemplateArgSpellingForCflatType(constArg ? typeArg.substr(6) : typeArg, spelling))
                return noMatch("an explicit type argument cannot be spelled in C++");
            cxxExplicitArgs.push_back(constArg ? "const " + spelling : std::move(spelling));
        }

        std::string explicitSuffix;
        if (!cxxExplicitArgs.empty())
        {
            explicitSuffix = "<";
            for (size_t i = 0; i < cxxExplicitArgs.size(); ++i)
            {
                if (i != 0) explicitSuffix += ", ";
                explicitSuffix += cxxExplicitArgs[i];
            }
            explicitSuffix += ">";
        }
        const bool instance = selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember;
        /*
         * A BINARY OPERATOR is asked for as an EXPRESSION, not as a named call: `p0 + p1` lets
         * C++ consider every candidate the operator has - the namespace's templates, a hidden
         * friend, a member, and the C++20 rewritten and reversed forms - where `ns::operator+(..)`
         * sees only the named overload set and loses all three.
         */
        const bool infixForm = !infixOperator.empty() && !instance
            && parameterSpellings.size() == 2;
        auto makeTargetCall = [&](const std::vector<std::string>& calls) {
            std::string targetCall;
            if (infixForm) targetCall = calls[0] + " " + infixOperator + " " + calls[1];
            else if (instance)
                targetCall = calls.front() + explicitSuffix + "(";
            else
            {
                const std::string staticTarget = selected->kind
                    == cflat_cinterop::RawFunctionTemplate::StaticMember
                    ? ownerSpelling + "::" + selected->memberName : selected->cxxSpelling;
                // An unqualified spelling (unnamed-namespace overloads) is parenthesised: no ADL.
                targetCall = staticTarget.find("::") != std::string::npos
                        || selected->kind == cflat_cinterop::RawFunctionTemplate::StaticMember
                    ? TemplateNameJoin(staticTarget, explicitSuffix) + "("
                    : "(" + TemplateNameJoin(staticTarget, explicitSuffix) + ")(";
            }
            if (!infixForm)
            {
                for (size_t i = instance ? 1u : 0u; i < calls.size(); ++i)
                {
                    if (i != (instance ? 1u : 0u)) targetCall += ", ";
                    targetCall += calls[i];
                }
                targetCall += ")";
            }
            return targetCall;
        };

        std::vector<size_t> dependencyGroups;
        auto addDependencyGroup = [&](size_t group) {
            if (std::find(dependencyGroups.begin(), dependencyGroups.end(), group)
                == dependencyGroups.end())
                dependencyGroups.push_back(group);
        };
        auto collectTypeDependencies = [&](auto&& self, const std::string& type) -> void {
            std::string base = type;
            while (!base.empty() && base.back() == '*') base.pop_back();
            // A pointer template argument demangles with its "ptr" suffix still in the name
            // ("cpptw.Twinptr"); the owner is registered under the pointee.
            while (!cxxTypeOwnerGroup_.contains(base) && base.size() > 3 && base.ends_with("ptr")
                   && base.find('$') == std::string::npos)
                base.resize(base.size() - 3);
            if (auto owner = cxxTypeOwnerGroup_.find(base);
                owner != cxxTypeOwnerGroup_.end()
                && owner->second < cxxImportGroups_.size()
                && !cxxImportGroups_[owner->second].headers.empty())
                addDependencyGroup(owner->second);
            if (auto deps = cxxTypeOwnerDependencyGroups_.find(base);
                deps != cxxTypeOwnerDependencyGroups_.end())
                for (size_t dep : deps->second)
                    if (dep < cxxImportGroups_.size() && !cxxImportGroups_[dep].headers.empty())
                        addDependencyGroup(dep);
            TypeSpelling parsed;
            if (!DemangleType(*this, base, parsed)) return;
            for (const auto& arg : parsed.args)
                self(self, MangleType(*this, arg));
        };
        for (const auto& argument : arguments)
        {
            collectTypeDependencies(collectTypeDependencies, cflatTypeOf(argument));
            for (const std::string& type : FunctionValueSignatureTypes(argument))
                collectTypeDependencies(collectTypeDependencies, type);
            auto collectConstructionDependencies = [&](auto&& self,
                                                        const NamedVariable& construction) -> void {
                if (!construction.IsCxxDirectConstruction) return;
                collectTypeDependencies(collectTypeDependencies,
                                        construction.RareFields.get().CxxDirectConstructionType);
                for (const NamedVariable& child : construction.RareFields.get().CxxDirectConstructionArguments)
                {
                    collectTypeDependencies(collectTypeDependencies, cflatTypeOf(child));
                    self(self, child);
                }
            };
            collectConstructionDependencies(collectConstructionDependencies, argument);
        }
        for (const std::string& explicitArg : explicitArgs)
            if (!explicitArg.starts_with("#"))
                collectTypeDependencies(collectTypeDependencies, explicitArg);

        std::string generatedTypeSource;
        std::set<size_t> generatedDependencyGroups;
        std::unordered_set<std::string> incompleteTypes;
        std::vector<std::string> generatedTypeArguments;
        generatedTypeArguments.reserve(arguments.size() + explicitArgs.size());
        if (selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember)
            generatedTypeArguments.push_back(ownerType);
        auto appendConstructionTypeArguments = [&](auto&& self,
                                                    const NamedVariable& construction) -> void {
            if (!construction.IsCxxDirectConstruction) return;
            generatedTypeArguments.push_back(construction.RareFields.get().CxxDirectConstructionType);
            for (const NamedVariable& child : construction.RareFields.get().CxxDirectConstructionArguments)
            {
                generatedTypeArguments.push_back(cflatTypeOf(child));
                self(self, child);
            }
        };
        for (const auto& argument : arguments)
        {
            generatedTypeArguments.push_back(cflatTypeOf(argument));
            appendConstructionTypeArguments(appendConstructionTypeArguments, argument);
        }
        for (const std::string& explicitArg : explicitArgs)
            if (!explicitArg.starts_with("#")) generatedTypeArguments.push_back(explicitArg);
        GeneratedCxxDefinitionsFor(generatedTypeArguments, generatedTypeSource,
                                   generatedDependencyGroups, incompleteTypes);
        for (size_t groupIndex : generatedDependencyGroups)
            addDependencyGroup(groupIndex);

        auto makeWrapperName = [&](const std::vector<std::string>& calls) {
            std::string hashKey = lookupName + std::to_string(selected->kind) + infixOperator;
            for (const auto& p : parameterSpellings) hashKey += p;
            for (const auto& a : calls) hashKey += "|call|" + a;
            for (const auto& a : cxxExplicitArgs) hashKey += a;
            for (const auto& brace : braceArguments)
            {
                hashKey += "|brace|";
                hashKey += std::to_string(brace.parameterIndex);
                hashKey += std::to_string(brace.elements.size());
                hashKey += braceElementSpelling(brace, {});
            }
            const std::string name = std::format("__cflat_tpl_{:016x}", HashWrapperKey(hashKey));
            cxxDiagnosticWrappers_[name] = { lookupName, std::string() };  // diagnostics only
            return name;
        };
        auto makeWrapperInput = [&](const std::string& name, const std::vector<std::string>& calls,
                                    const std::string& helperPreamble = std::string()) {
            std::string wrapperSource = wrapperNeedsInitializerList
                ? "#include <initializer_list>\n" : std::string();
            wrapperSource += "extern \"C\" __attribute__((weak)) decltype(auto) " + name + "(";
            for (size_t i = 0; i < parameterSpellings.size(); ++i)
            {
                if (i != 0) wrapperSource += ", ";
                wrapperSource += parameterSpellings[i] + " p" + std::to_string(i);
            }
            wrapperSource += ")";
            if (selected->isNoexcept && !infixForm) wrapperSource += " noexcept";
            wrapperSource += " { " + wrapperBodyPrefix + "return " + makeTargetCall(calls) + "; }\n";
            return generatedTypeSource + helperPreamble + wrapperSource;
        };
        std::string wrapperName = makeWrapperName(callArguments);
        size_t nonExactSelectedArgument = arguments.size();
        std::vector<std::pair<size_t, bool>> convertedSelectedArguments;
        /*
         * 1: a string literal binding `const char (&)[N]` (a deduced `U&&`) or `const char *`, passed as it is.
         * 2: converted at the call site after every argument ran (SwitchCxxDirectByValueCall): an
         *    arithmetic value to an arithmetic parameter, or a class value sliced to a trivially
         *    copyable public non-virtual base when no later argument can write the source first. Free
         *    templates only: member-template legs still pin the wrapper's counts (test_cpp_interop 47155).
         */
        const auto directConversion = [&](const NamedVariable& argument, const std::string& param,
                                          bool lastArgument, bool memberTemplate,
                                          bool& sourceUnsigned) -> int {
            if (auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(argument.Primary))
                if (auto length = stringLiteralLenByPtr.find(constant); length != stringLiteralLenByPtr.end())
                {
                    const char* element = argument.TypeAndValue.TypeName == "c8" ? "char8_t" : "char";
                    const std::string squeezed = SqueezeCxxSpelling(param);
                    return squeezed == SqueezeCxxSpelling(std::format("const {} (&)[{}]", element, length->second + 1))
                        || squeezed == SqueezeCxxSpelling(std::format("const {} *", element)) ? 1 : 0;
                }
            if (memberTemplate || argument.Primary == nullptr || argument.TypeAndValue.Pointer
                || argument.TypeAndValue.IsCxxRef()
                || argument.TypeAndValue.IsRvalueRef || argument.RarePtrs.get().CxxEarlyCopySlot != nullptr
                || argument.RarePtrs.get().CxxEarlyCopyDecision != nullptr)
                return 0;
            TypeAndValue target;
            if (!MapCTypeToTypeAndValue(param, target, true) || target.Pointer || target.IsCxxRef()
                || target.IsRvalueRef || target.IsFunctionPointer)
                return 0;
            llvm::Type* from = argument.Primary->getType();
            if (target.IsPrimitive() && target.TypeName != "void" && target.Rare.get().EnumBacking.empty())
            {
                llvm::Type* to = GetType(target);
                if (to == nullptr || !(to->isIntegerTy() || to->isFloatingPointTy())
                    || !(from->isIntegerTy() || from->isFloatingPointTy()))
                    return 0;
                TypeAndValue source;
                source.TypeName = !argument.TypeAndValue.Rare.get().EnumBacking.empty()
                    ? argument.TypeAndValue.Rare.get().EnumBacking : cflatTypeOf(argument);
                sourceUnsigned = source.TypeName == "bool" || source.IsUnsignedInteger() != -1;
                return 2;
            }
            uint64_t offset = 0;
            bool inaccessible = false;
            if (lastArgument && IsCxxRecord(target.TypeName) && IsCxxRecord(argument.TypeAndValue.TypeName)
                && IsCxxTriviallyCopyableRecord(target.TypeName)
                && FindCxxBaseOffset(argument.TypeAndValue.TypeName, target.TypeName, offset, inaccessible)
                && !inaccessible)
                return 2;
            return 0;
        };
        const auto exactSelectedParameters = [&](const CSigEntry& sig) -> bool {
            nonExactSelectedArgument = arguments.size();
            convertedSelectedArguments.clear();
            std::string fnType = sig.selectedCalleeType;
            if (sig.isInstanceTemplateWrapper)
            {
                std::string qualifiers;
                if (!SplitCxxMethodQualifiers(sig.selectedCalleeType, fnType, qualifiers)) return false;
            }
            if (fnType.empty() || fnType.back() != ')') return false;
            const size_t argumentOffset = sig.isInstanceTemplateWrapper ? 1 : 0;
            if (arguments.size() < argumentOffset) return false;
            size_t open = std::string::npos;
            for (int depth = 0, i = static_cast<int>(fnType.size()) - 1; i >= 0; --i)
            {
                if (fnType[i] == ')') ++depth;
                else if (fnType[i] == '(' && --depth == 0) { open = static_cast<size_t>(i); break; }
            }
            if (open == std::string::npos) return false;
            const std::string list = fnType.substr(open + 1, fnType.size() - open - 2);
            std::vector<std::string> params;
            if (list != "void" && !list.empty())
            {
                int depth = 0;
                std::string current;
                for (char c : list)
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
            const size_t argumentCount = arguments.size() - argumentOffset;
            if (argumentCount > params.size()) return false;
            for (const std::string& param : params)
                if (param.find("...") != std::string::npos) return false;
            const auto sameClassReferenceBinding = [&](const NamedVariable& argument,
                                                       const std::string& sourceSpelling,
                                                       const std::string& param) {
                // The comma split leaves a leading space; only MarkCxxReferenceField marks a C++ reference.
                const std::string spelled = param.substr(param.find_first_not_of(' '));
                TypeAndValue target;
                if (!MapCTypeToTypeAndValue(spelled, target, true)) return false;
                MarkCxxReferenceField(spelled, target, true);
                if ((!target.IsCxxRef() && !target.IsRvalueRef)
                    || target.IsCxxRefToPointer || target.IsFunctionPointer)
                    return false;
                if (target.IsRvalueRef && !argument.IsRvalue) return false;
                if (target.IsCxxRef() && !target.IsRvalueRef && !target.CxxConstRef()
                    && (argument.IsRvalue || argument.TypeAndValue.IsConstObject()))
                    return false;
                if (!target.CxxConstRef() && argument.TypeAndValue.IsConstObject()) return false;
                TypeAndValue source;
                if (!MapCTypeToTypeAndValue(sourceSpelling, source, true)) return false;
                target.DropCxxRef();
                target.Pointer = false;
                target.ElemPointer = false;
                target.PointerDepth = 0;
                if (source.Pointer || source.IsCxxRef() || source.IsRvalueRef
                    || !IsCxxRecord(source.TypeName) || !IsCxxRecord(target.TypeName))
                    return false;
                return ResolveTypeAlias(source.TypeName) == ResolveTypeAlias(target.TypeName);
            };
            for (size_t i = 0; i < argumentCount; ++i)
            {
                const NamedVariable& argument = arguments[i + argumentOffset];
                if (argument.IsCxxDirectConstruction) return false;
                std::string type = cflatTypeOf(argument);
                std::string spelling;
                if (type.empty() || !cxxTemplateArgumentSpelling(type, spelling)) return false;
                if (SqueezeCxxSpelling(spelling) != SqueezeCxxSpelling(params[i]))
                {
                    if (sameClassReferenceBinding(argument, spelling, params[i])) continue;
                    bool sourceUnsigned = false;
                    const int conversion = directConversion(argument, params[i], i + 1 == argumentCount,
                                                            sig.isInstanceTemplateWrapper, sourceUnsigned);
                    if (conversion == 2)
                        convertedSelectedArguments.emplace_back(i + argumentOffset, sourceUnsigned);
                    if (conversion != 0) continue;
                    // CXXCALL2: an early-moved `move x` into another by-value class is converted in
                    // its slot by the direct route (SwitchCxxDirectByValueCall retargets it).
                    if (TypeAndValue target; !sig.isInstanceTemplateWrapper && argument.IsExplicitMove
                        && argument.RarePtrs.get().CxxEarlyCopySlot != nullptr && argument.RarePtrs.get().CxxEarlyCopyJoin == nullptr
                        && MapCTypeToTypeAndValue(params[i].substr(params[i].find_first_not_of(' ')),
                                                  target, true)
                        && !target.Pointer && !target.IsCxxRef() && !target.IsRvalueRef
                        && IsCxxRecord(target.TypeName))
                        continue;
                    nonExactSelectedArgument = i + argumentOffset;
                    return false;
                }
            }
            return true;
        };
        // An infix operator wrapper registers under its own unique name, never under the shared
        // "ns.operatorX" one: that name is the non-template free operators' candidate set, and a
        // wrapper built for ONE operand pair must not answer for a different pair.
        /*
         * So does a wrapper whose scalar parameters were spelled by value category (`int &` for an
         * lvalue, `int` for an rvalue): under the shared name, an lvalue call could resolve to an
         * rvalue sibling. Named operators keep the shared name; their callers collect by name.
         */
        const bool uniqueForCategory = categorySensitive && infixOperator.empty()
            && !functionName.starts_with("operator")
            && functionName.find(".operator") == std::string::npos;
        const bool uniqueForFunctionPointerSlot = !functionPointerCallerSlots.empty()
            || !constructionFunctionPointerSlots.empty();
        // A spelled top-level cv needs its own wrapper because CFlat signatures omit it.
        const bool uniqueForCv = cvSpelled && infixOperator.empty()
            && !functionName.starts_with("operator")
            && functionName.find(".operator") == std::string::npos;
        const bool uniqueForBraceBacking = !scalarBackedParams.empty() || !classBackedParams.empty();
        if (!explicitArgs.empty() || infixForm || uniqueForCategory || uniqueForCv
            || uniqueForFunctionPointerSlot || uniqueForBraceBacking || uniqueRegistration || closureArgument
            || literalArrayArgument || hasDirectConstructionArgument)
        {
            registeredName = wrapperName;
            if (functionTable.find(wrapperName) != functionTable.end()
                && scalarBackedParams.empty() && classBackedParams.empty())
            {
                ExpandCxxBraceArguments(arguments, braceArguments);
                // A repeat call takes the direct by-value route its first call took; a probe wrapper
                // (its prvalue is never built) must never be called.
                auto routed = cxxDirectRoutedTemplateWrappers_.find(wrapperName);
                if (routed == cxxDirectRoutedTemplateWrappers_.end()) return true;
                const CxxDirectRoute route = routed->second;
                const CSigEntry* sig = nullptr;
                if (auto sigs = cxxFunctionSignatures_.find(wrapperName); sigs != cxxFunctionSignatures_.end())
                    for (auto it = sigs->second.rbegin(); it != sigs->second.rend() && sig == nullptr; ++it)
                        if (it->linkageName == wrapperName) sig = &*it;
                if (sig != nullptr && exactSelectedParameters(*sig)
                    && (!route.probe || convertedSelectedArguments.empty()))
                {
                    lastCxxFreeWrapperLinkage_ = wrapperName;
                    if (!SwitchCxxDirectByValueCall(functionName, arguments, registeredName, error, false,
                                                    route.probe ? &route.probeArguments : nullptr, false,
                                                    &convertedSelectedArguments))
                        return false;
                }
                if (route.probe && registeredName == wrapperName)
                {
                    error = std::format("C++ function template '{}' cannot pass class '{}' by value with these "
                                        "arguments: its forwarding wrapper cannot move or copy that class",
                                        lookupName, DisplayCxxClassName(route.probeClass));
                    return false;
                }
                return true;
            }
        }
        auto groupIt = cxxFunctionTemplateOwnerGroup_.find(selected->name);
        if (groupIt == cxxFunctionTemplateOwnerGroup_.end())
            return noMatch("the template's import group is unavailable");
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencyGroups);
        if (group.headers.empty()) return noMatch("the template's import group is unavailable");
        CxxRequestGroupScope groupScope(*this, &group);

        CSigEntry bound;
        std::string wrapperError;
        const bool allowIncremental = true;
        bool wrapped = RequestGeneratedCxxWrapper(group, makeWrapperInput(wrapperName, callArguments),
                                                  wrapperName, "TPL", bound, wrapperError,
                                                  incompleteTypes.empty(), allowIncremental);
        bool directByvalProbe = false;
        size_t directByvalProbeArgument = arguments.size();
        std::vector<size_t> directByvalProbeArguments;
        if (!wrapped && (selected->kind == cflat_cinterop::RawFunctionTemplate::Free
                         || selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember)
            && infixOperator.empty() && braceArguments.empty() && !hasDirectConstructionArgument)
        {
            const std::string originalWrapperError = wrapperError;
            const std::string originalWrapperCause = lastCxxWrapperCause_;
            const std::vector<std::string> originalWrapperCauseKeys = lastCxxWrapperCauseKeys_;
            const std::string causeLine = CxxFirstDiagnosticLine(originalWrapperCause);
            const bool constructorRefusal = causeLine.find("deleted constructor") != std::string::npos
                || causeLine.find("private constructor") != std::string::npos;
            if (constructorRefusal)
            {
                const size_t argumentOffset =
                    selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember ? 1 : 0;
                auto leaves = [](auto&& self, const NamedVariable& value) -> size_t {
                    if (!value.IsCxxDirectConstruction) return 1;
                    size_t count = 0;
                    for (const NamedVariable& child : value.RareFields.get().CxxDirectConstructionArguments)
                        count += self(self, child);
                    return count;
                };
                auto sameDiagnosticType = [&](const std::string& spelling) {
                    if (spelling.empty()) return false;
                    std::string normalized = spelling;
                    while (normalized.starts_with("::")) normalized.erase(0, 2);
                    return causeLine.find("'" + normalized + "'") != std::string::npos;
                };
                std::vector<std::pair<size_t, std::string>> probeArguments;
                std::vector<size_t> probeArgumentIndices;
                size_t flatArgument = 0;
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    const NamedVariable& argument = arguments[i];
                    if (i >= argumentOffset && argument.IsRvalue && argument.IsCxxPrvalueTemp
                        && (argument.Storage != nullptr || argument.RarePtrs.get().CxxEarlyCopySlot != nullptr)
                        && !argument.TypeAndValue.Pointer && !argument.TypeAndValue.IsCxxRef()
                        && IsCxxRecord(argument.TypeAndValue.TypeName)
                        && IsCxxFunctionTemplateParameterByValue(
                            functionName, ownerType, i - argumentOffset,
                            arguments.size() - argumentOffset))
                    {
                        std::string spelling;
                        const std::string sourceType = cflatTypeOf(argument);
                        if (CxxSpellingForCflatType(sourceType, spelling))
                        {
                            if (sameDiagnosticType(spelling))
                                directByvalProbeArgument = i;
                            probeArguments.emplace_back(flatArgument, std::move(spelling));
                            probeArgumentIndices.push_back(i);
                        }
                    }
                    flatArgument += leaves(leaves, argument);
                }
                if (directByvalProbeArgument < arguments.size())
                {
                    std::vector<std::string> probeCalls = callArguments;
                    std::string helperPreamble;
                    for (const auto& [flatIndex, spelling] : probeArguments)
                    {
                        if (flatIndex >= probeCalls.size()) continue;
                        const std::string helper = std::format(
                            "__cflat_tpl_byval_probe_{:016x}",
                            HashWrapperKey(wrapperName + "|" + std::to_string(flatIndex)));
                        helperPreamble += "namespace { " + spelling + " " + helper
                            + "() { __builtin_unreachable(); } }\n";
                        probeCalls[flatIndex] = helper + "()";
                    }
                    std::string probeError;
                    if (RequestGeneratedCxxWrapper(
                            group, makeWrapperInput(wrapperName, probeCalls, helperPreamble),
                            wrapperName, "TPL", bound, probeError, incompleteTypes.empty(),
                            allowIncremental))
                    {
                        wrapped = true;
                        directByvalProbe = true;
                        directByvalProbeArguments = std::move(probeArgumentIndices);
                        wrapperError.clear();
                    }
                    else
                    {
                        wrapperError = originalWrapperError;
                        lastCxxWrapperCause_ = originalWrapperCause;
                        lastCxxWrapperCauseKeys_ = originalWrapperCauseKeys;
                    }
                }
            }
        }
        // T-constst3: clang's selected callee must take each deferred `?:` argument by const reference.
        for (size_t i = 0; wrapped && i < arguments.size(); ++i)
            if (arguments[i].IsCxxDirectConstruction && !arguments[i].RareFields.get().CxxDeferredTernaryShape.empty()
                && (i >= bound.conditionalArgumentKinds.size() || bound.conditionalArgumentKinds[i] != '='))
            {
                error = std::format("the '?:' argument {} of C++ '{}' takes the class of its other arm, but "
                                    "the overload clang selects does not take that class by reference there",
                                    i + 1, functionName);
                return false;
            }
        // Only a result that IS a CFlat closure (or a reference to one) takes the closure-result
        // adapters. A record holding a closure (a holder, OwnedBox) is a plain record result.
        std::string baseReturnClosureSpelling = bound.retSpelling;
        const bool baseReturnsConstClosure = baseReturnClosureSpelling.starts_with("const ");
        if (baseReturnsConstClosure)
            baseReturnClosureSpelling.erase(0, 6);
        const bool baseWrapperReturnsClosure = wrapped
            && baseReturnClosureSpelling.starts_with("__cflat_closure<");
        const bool closureReferenceMayDangle = std::any_of(
            arguments.begin(), arguments.end(), [](const NamedVariable& argument) {
                return !argument.RareFields.get().CxxClosureSignature.empty() && !argument.CxxClosureBorrowed;
            });
        // Refuse before the adapters: their address-of an xvalue would leak clang's text.
        if (closureArgument && closureReferenceMayDangle && wrapped
            && IsCxxClosureReferenceResult(bound.retSpelling))
        {
            error = CxxClosureReferenceResultRefusal(lookupName);
            return false;
        }
        if (closureArgument && (!wrapped || baseWrapperReturnsClosure))
        {
            const auto closureSources = CxxClosureResultSources(arguments);
            // With several closure classes each adapter also asserts which one the result is.
            std::string resultClass;
            auto makeValueAdapter = [&](const std::string& name,
                                        const std::vector<std::string>& calls) {
                std::string source = wrapperNeedsInitializerList
                    ? "#include <initializer_list>\n" : std::string();
                source += "extern \"C\" __attribute__((weak)) void " + name + "(";
                for (size_t i = 0; i < parameterSpellings.size(); ++i)
                {
                    if (i != 0) source += ", ";
                    source += parameterSpellings[i] + " p" + std::to_string(i);
                }
                source += ")";
                if (selected->isNoexcept && !infixForm) source += " noexcept";
                source += " { " + wrapperBodyPrefix + "auto result = " + makeTargetCall(calls) + "; ";
                if (!resultClass.empty())
                    source += "static_assert(__is_same(decltype(result), " + resultClass + ")); ";
                source += "result.release_to(p" + std::to_string(parameterSpellings.size() - 1) + "); }\n";
                return generatedTypeSource + source;
            };
            auto makeReferenceAdapter = [&](const std::string& name,
                                            const std::vector<std::string>& calls) {
                std::string source = wrapperNeedsInitializerList
                    ? "#include <initializer_list>\n" : std::string();
                source += "extern \"C\" __attribute__((weak)) void *" + name + "(";
                for (size_t i = 0; i < parameterSpellings.size(); ++i)
                {
                    if (i != 0) source += ", ";
                    source += parameterSpellings[i] + " p" + std::to_string(i);
                }
                source += ")";
                if (selected->isNoexcept && !infixForm) source += " noexcept";
                // A closure prvalue would take the address of a temporary that dies at the return:
                // the check fails the wrapper, so the value adapter takes it.
                const std::string targetCall = makeTargetCall(calls);
                const std::string resultType = "decltype(" + targetCall + ")";
                source += " { " + wrapperBodyPrefix;
                if (!resultClass.empty())
                    source += "static_assert(__is_same(__remove_cvref(" + resultType + "), " + resultClass + ")); ";
                source += "static_assert(__is_lvalue_reference(" + resultType
                    + ") || __is_rvalue_reference(" + resultType + ") || !__cflat_is_closure_value<"
                    + resultType + ">::value); return const_cast<void *>(static_cast<const void *>(&"
                    + targetCall + ")); }\n";
                return generatedTypeSource + source;
            };

            CSigEntry referenceBound;
            std::string baseReturnSpelling = bound.retSpelling;
            while (!baseReturnSpelling.empty()
                   && std::isspace(static_cast<unsigned char>(baseReturnSpelling.back())))
                baseReturnSpelling.pop_back();
            const bool baseReturnsReference = baseReturnSpelling.ends_with('&');
            const std::string baseWrapperName = wrapperName;
            const std::string baseWrapperError = wrapperError;
            for (size_t source = 0; source < closureSources.size()
                     && closureResultKind == FunctionSymbol::CxxClosureResultKind::None; ++source)
            {
                closureResultType = CxxClosureResultTypeOf(*closureSources[source]);
                std::string classTag;
                if (closureSources.size() > 1)
                {
                    resultClass = "__cflat_closure<"
                        + closureSources[source]->RareFields.get().CxxClosureSignature + ">";
                    classTag = "_c" + std::to_string(source);
                }
                const std::string referenceName = std::format(
                    "__cflat_tpl_closure_ref_{:016x}", HashWrapperKey(baseWrapperName)) + classTag;
                if ((!baseWrapperReturnsClosure || baseReturnsReference)
                    && RequestGeneratedCxxWrapper(group, makeReferenceAdapter(referenceName, callArguments),
                        referenceName, "TPL_CLOSURE_REF",
                        referenceBound, wrapperError, incompleteTypes.empty(), allowIncremental))
                {
                    wrapperName = referenceName;
                    registeredName = referenceName;
                    bound = std::move(referenceBound);
                    closureResultKind = FunctionSymbol::CxxClosureResultKind::Reference;
                }
                else if (!baseWrapperReturnsClosure || !baseReturnsReference)
                {
                    parameterSpellings.push_back("void *");
                    const std::string valueName = makeWrapperName(callArguments) + classTag;
                    CSigEntry valueBound;
                    const std::string valueSource = makeValueAdapter(valueName, callArguments);
                    parameterSpellings.pop_back();
                    if (RequestGeneratedCxxWrapper(group, valueSource, valueName, "TPL_CLOSURE_VALUE",
                                                   valueBound, wrapperError,
                                                   incompleteTypes.empty(), allowIncremental))
                    {
                        wrapperName = valueName;
                        registeredName = valueName;
                        bound = std::move(valueBound);
                        closureResultKind = FunctionSymbol::CxxClosureResultKind::Value;
                    }
                }
            }
            wrapped = closureResultKind != FunctionSymbol::CxxClosureResultKind::None;
            // The class checks above are ours: report clang's error for the call itself.
            if (!wrapped && closureSources.size() > 1)
            {
                wrapperError = baseWrapperError;
                // `return [f, g](int x) {...};`: a C++ lambda class, which no CFlat type names.
                if (wrapperError.find("return type '(lambda at ") != std::string::npos)
                {
                    error = std::format("C++ '{}' returns a new C++ closure; CFlat has no type for it - "
                                        "call the closure inside C++ or return a std::function", lookupName);
                    return false;
                }
            }
        }
        // A closure-free failure keeps the literal retry and the copy-sink probe below.
        if (!wrapped && closureArgument)
        {
            lastCxxRequestClangRejected_ = true;
            return noMatch(wrapperError);
        }
        if (wrapped)
            for (size_t i = functionArgumentOffset; i < arguments.size(); ++i)
            {
                const auto& argument = arguments[i];
                if (argument.RareFields.get().CxxClosureSignature.empty()
                    || !(argument.IsBonded || argument.ContainsBondedClosure
                         || !argument.RareFields.get().LambdaReferenceCaptureNames.empty()))
                    continue;
                size_t parameterIndex = i - functionArgumentOffset;
                if (selected->hasParameterPack && !selected->parameterTypes.empty()
                    && parameterIndex >= selected->parameterTypes.size() - 1)
                    parameterIndex = selected->parameterTypes.size() - 1;
                const std::string parameterName = parameterIndex < selected->parameterNames.size()
                    ? selected->parameterNames[parameterIndex] : std::string();
                if (!parameterName.empty()
                    && bound.closureKeptParams.find("," + parameterName + ",")
                        != std::string::npos)
                {
                    error = std::format(
                        "a by-reference closure passed to C++ '{}' cannot be retained because its "
                        "captured local may leave scope", lookupName);
                    return false;
                }
            }
        if (closureArgument && closureReferenceMayDangle && wrapped
            && (closureResultKind == FunctionSymbol::CxxClosureResultKind::Reference
                || IsCxxClosureReferenceResult(bound.retSpelling)))
        {
            error = CxxClosureReferenceResultRefusal(lookupName);
            return false;
        }
        if (closureResultKind == FunctionSymbol::CxxClosureResultKind::Reference)
        {
            closureResultType.IsAlias = true;
            closureResultType.MarkCxxRef();
            // `const F&` stays const: a write through the result is refused like any const result.
            closureResultType.SetCxxConstRef(baseReturnsConstClosure);
        }
        if (closureArgument && wrapped && !bound.ret.Pointer && !bound.ret.IsFunctionPointer
            && IsCxxRecord(bound.ret.TypeName))
        {
            EnsureCxxRecordProjected(bound.ret.TypeName, false);
            bool closureForwarded = false;
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                // A closure variable crosses as its own caller-frame slot: a kept reference is fine.
                if (arguments[i].RareFields.get().CxxClosureSignature.empty() || arguments[i].CxxClosureBorrowed) continue;
                size_t parameterIndex = i - functionArgumentOffset;
                if (i < functionArgumentOffset) continue;
                if (selected->hasParameterPack && !selected->parameterTypes.empty()
                    && parameterIndex >= selected->parameterTypes.size() - 1)
                    parameterIndex = selected->parameterTypes.size() - 1;
                if (parameterIndex < selected->forwardingReferenceParameters.size()
                    && selected->forwardingReferenceParameters[parameterIndex])
                    closureForwarded = true;
            }
            const bool returnedOpaqueReferenceSlot =
                CxxRecordStoresForwardedClosureReference(bound.ret.TypeName,
                    bound.retSpelling.find("__cflat_closure<") != std::string::npos);
            if (closureForwarded && returnedOpaqueReferenceSlot)
            {
                error = std::format("cannot forward a CFlat closure to C++ '{}': its result stores "
                    "a reference to the forwarding argument, and CFlat cannot provide the required "
                    "caller-owned C++ closure slot", lookupName);
                return false;
            }
        }
        std::vector<std::string> boundCalls = callArguments;
        /*
         * First try the ordinary forwarded argument. If clang cannot bind it, retry string and
         * integer-null literals with their original source category in a separately keyed wrapper.
         */
        if (!wrapped && !literalCallArguments.empty())
        {
            std::vector<std::string> literalCalls = callArguments;
            for (const auto& [index, spelling] : literalCallArguments) literalCalls[index] = spelling;
            const std::string literalName = makeWrapperName(literalCalls);
            if (functionTable.find(literalName) != functionTable.end())
            {
                registeredName = literalName;
                ExpandCxxBraceArguments(arguments, braceArguments);
                return true;
            }
            const std::string forwardedCause = lastCxxWrapperCause_;
            const std::vector<std::string> forwardedCauseKeys = lastCxxWrapperCauseKeys_;
            CSigEntry literalBound;
            std::string literalError;
            if (RequestGeneratedCxxWrapper(group, makeWrapperInput(literalName, literalCalls),
                                           literalName, "TPL", literalBound, literalError,
                                           incompleteTypes.empty(), allowIncremental))
            {
                wrapped = true;
                boundCalls = literalCalls;
                wrapperName = literalName;
                registeredName = literalName;
                bound = std::move(literalBound);
            }
            else if (wrapperError.find("consteval") != std::string::npos
                     && literalError.find("unavailable") != std::string::npos)
                wrapperError = std::move(literalError);
            else
            {
                lastCxxWrapperCause_ = forwardedCause;
                lastCxxWrapperCauseKeys_ = forwardedCauseKeys;
            }
        }
        if (!wrapped)
        {
            lastCxxRequestClangRejected_ = true;
            lastCxxRequestNoViableAtRequest_ = lastCxxWrapperNoViableAtRequest_;
            // Clang's own errors and notes for this failure; the move probe below overwrites them.
            const std::string wrapperCause = lastCxxWrapperCause_ + "\n" + wrapperError;
            // A refused non-template overload taking the element by const reference (assign,
            // insert(pos, x)) is the copy the call needed, when clang named that copy.
            if (instance && arguments.size() > 1)
            {
                const std::vector<NamedVariable> userArgs(arguments.begin() + 1, arguments.end());
                const std::string bareName = functionName.substr(functionName.rfind('.') + 1);
                size_t sinkIndex = 0;
                std::string sinkParam, sinkCause;
                bool refusedRvalue = false;
                if (FindRefusedCxxCopySink(ownerType, bareName, userArgs, sinkIndex, sinkParam,
                                           sinkCause, refusedRvalue))
                {
                    // Suggest 'move x' only when a bound T&& or by-value overload takes it.
                    const std::string& sinkType = userArgs[sinkIndex].TypeAndValue.TypeName;
                    bool boundMoveSink = false;
                    if (auto bound = functionTable.find(functionName); bound != functionTable.end())
                        for (const auto& symbol : bound->second)
                        {
                            if (!symbol.IsCxx || symbol.Parameters.size() != arguments.size())
                                continue;
                            const auto& p = symbol.Parameters[sinkIndex + 1];
                            boundMoveSink = boundMoveSink || p.IsRvalueRef
                                || (!p.IsAlias && !p.CxxConstRef() && !p.Pointer
                                    && p.TypeName == sinkType);
                        }
                    error = CxxDeletedCopyMessage(userArgs[sinkIndex], sinkParam, bareName,
                                                  boundMoveSink);
                    const std::string causeLine = CxxFirstDiagnosticLine(sinkCause);
                    if (!causeLine.empty()) error += std::format(" (clang: {})", causeLine);
                    return false;
                }
                // The member access deferred this refusal for the arguments; they do not
                // explain it, so report it as it stands.
                if (IsCxxElementCopySinkRefusal(ownerType, bareName))
                    if (const CxxClassInfo* info = GetCxxClassInfo(ownerType))
                        if (auto refusal = info->refusedMembers.find(bareName);
                            refusal != info->refusedMembers.end())
                        {
                            error = std::format("member '{}' of C++ class '{}' {}", bareName,
                                                DisplayCxxClassName(ownerType), refusal->second);
                            return false;
                        }
            }
            /*
             * Clang selected a callee (free, static, or non-template member of a class template)
             * that takes the argument by const reference: no copy happens at the call, so the
             * copy clang blames is in its body. Relay that body diagnostic, not the argument copy.
             */
            const std::string selectedSymbol = !bound.selectedCalleeSymbol.empty()
                ? bound.selectedCalleeSymbol.get()
                : !bound.selectedBodyCalleeSymbol.empty() ? bound.selectedBodyCalleeSymbol.get()
                : lastCxxWrapperSelectedSymbol_;
            auto calleeTakesConstRefAt = [&](size_t index, const std::string& typeName,
                                             const std::string& spelling) {
                for (const auto& [name, symbols] : functionTable)
                    for (const FunctionSymbol& symbol : symbols)
                        if (symbol.IsCxx && symbol.UniqueName == selectedSymbol
                            && symbol.Parameters.size() == arguments.size()
                            && symbol.Parameters[index].CxxConstRef()
                            && symbol.Parameters[index].TypeName == typeName)
                            return true;
                for (const auto& [recordName, record] : cxxRecordEntries_)
                    for (const auto& member : record.members)
                        if (member.linkageName == selectedSymbol
                            && member.paramTypes.size() == arguments.size()
                            && member.paramTypes[index] == "const " + spelling + " &")
                            return true;
                return false;
            };
            if (!selectedSymbol.empty() && !lastCxxWrapperCauseKeys_.empty())
                for (size_t i = instance ? 1u : 0u; i < arguments.size(); ++i)
                {
                    std::string spelling;
                    if (!IsCopyDeletedCxxLvalue(arguments[i])
                        || !CxxSpellingForCflatType(arguments[i].TypeAndValue.TypeName, spelling)
                        || !CxxDiagnosticBlamesCopyOf(wrapperCause, spelling)
                        || !calleeTakesConstRefAt(i, arguments[i].TypeAndValue.TypeName, spelling))
                        continue;
                    const std::string causeLine = CxxFirstDiagnosticLine(
                        lastCxxWrapperCause_.empty() ? wrapperError : lastCxxWrapperCause_);
                    error = causeLine.starts_with("clang: ") ? causeLine : "clang: " + causeLine;
                    return false;
                }
            /*
             * A forwarding pack binds an lvalue as T&. Blame its copy only when clang's own
             * diagnostic names the copy constructor of that argument's class.
             */
            for (size_t i = instance ? 1u : 0u; i < arguments.size(); ++i)
            {
                std::string spelling;
                if (!IsCopyDeletedCxxLvalue(arguments[i])
                    || !CxxSpellingForCflatType(arguments[i].TypeAndValue.TypeName, spelling)
                    || !CxxDiagnosticBlamesCopyOf(wrapperCause, spelling))
                    continue;
                const auto& names = selected->parameterNames;
                const size_t userIndex = instance ? i - 1 : i;
                const std::string paramName = names.empty() ? std::string("args")
                    : userIndex < names.size() ? names[userIndex] : names.back();
                /*
                 * The suffix only: offer 'move x' when the moved spelling really resolves. A
                 * bound non-template overload of the same arity takes a moved argument first (a
                 * harvested `emplace_back<T>(T&&)`), so it decides; otherwise the moved
                 * spelling must instantiate this template.
                 */
                bool siblingBound = false, siblingTakesMove = false;
                if (auto bound = functionTable.find(functionName); bound != functionTable.end())
                    for (const auto& symbol : bound->second)
                    {
                        if (!symbol.IsCxx || symbol.Parameters.size() != arguments.size()
                            || (instance && symbol.Parameters[0].TypeName != ownerType)
                            || symbol.UniqueName.starts_with("__cflat_tpl_"))
                            continue;
                        siblingBound = true;
                        siblingTakesMove = siblingTakesMove
                            || (symbol.Parameters[i].IsRvalueRef
                                && symbol.Parameters[i].TypeName
                                       == arguments[i].TypeAndValue.TypeName);
                    }
                bool moveRemedy = siblingBound && siblingTakesMove;
                if (!siblingBound)
                {
                    std::vector<NamedVariable> moved = arguments;
                    moved[i].IsExplicitMove = true;
                    std::string movedName, movedError;
                    moveRemedy = RequestCxxFunctionTemplate(functionName, ownerType, explicitArgs,
                                                            moved, braceArguments, movedName,
                                                            movedError, infixOperator);
                    lastCxxRequestClangRejected_ = true;
                }
                error = CxxDeletedCopyMessage(arguments[i], paramName, functionName, moveRemedy);
                return false;
            }
            return noMatch(wrapperError);
        }

        /*
         * Clang converted a scalar operand into a temporary of the WRAPPER's frame for the
         * selected operator's `const S&`: re-spell that formal as `const S&` so the caller's slot
         * is the temporary (see RequestCxxFreeFunction).
         */
        if (std::vector<CxxScalarRetarget> retarget;
            infixForm && PlanCxxOperatorScalarRetarget(bound, arguments, infixOperator, retarget))
        {
            const std::vector<std::string> sourceSpellings = parameterSpellings;
            for (const CxxScalarRetarget& entry : retarget)
            {
                parameterSpellings[entry.index] = "const " + entry.spelling + " &";
                boundCalls[entry.index] = "p" + std::to_string(entry.index);
            }
            const std::string retargetName = makeWrapperName(boundCalls);
            const std::string retargetInput = makeWrapperInput(retargetName, boundCalls);
            parameterSpellings = sourceSpellings;
            wrapperName = retargetName;
            registeredName = retargetName;
            if (functionTable.find(retargetName) != functionTable.end())
            {
                StageCxxOperatorScalarArguments(arguments, retarget);
                ExpandCxxBraceArguments(arguments, braceArguments);
                return true;
            }
            CSigEntry retargetBound;
            if (!RequestGeneratedCxxWrapper(group, retargetInput, retargetName, "TPL",
                                            retargetBound, wrapperError,
                                            incompleteTypes.empty(), allowIncremental))
            {
                lastCxxRequestClangRejected_ = true;
                return noMatch(wrapperError);
            }
            bound = std::move(retargetBound);
            StageCxxOperatorScalarArguments(arguments, retarget);
        }
        /*
         * Clang resolved over the literal's own array and the winner binds a `X *const &` to its
         * DECAYED pointer, a temporary of the wrapper frame: re-spell that formal so the CALLER's
         * slot is the temporary (full-expression lifetime), and require the re-spelled call to
         * select the same callee.
         */
        if (std::string retargetError; !RetargetCxxLiteralPointerTemporaries(
                bound, literalArrayParams, parameterSpellings, boundCalls,
                [&](const std::vector<std::string>& calls, std::string& name) {
                    name = makeWrapperName(calls);
                    return makeWrapperInput(name, calls);
                },
                [&](const std::string& name, const std::string& input, CSigEntry& out,
                    std::string& requestError) {
                    return RequestGeneratedCxxWrapper(group, input, name, "TPL", out, requestError,
                                                      incompleteTypes.empty(), allowIncremental);
                },
                lookupName, wrapperName, retargetError))
        {
            error = std::move(retargetError);
            return false;
        }
        else if (wrapperName != registeredName && literalArrayArgument
                 && functionTable.find(wrapperName) != functionTable.end())
        {
            registeredName = wrapperName;
            ExpandCxxBraceArguments(arguments, braceArguments);
            return true;
        }
        if (literalArrayArgument) registeredName = wrapperName;

        const bool instanceWrapper = selected->kind == cflat_cinterop::RawFunctionTemplate::InstanceMember;
        const std::string defaultRegisteredName = instanceWrapper ? functionName : lookupName;
        // A probe wrapper (its by-value prvalue is never built) registers under its unique name, so no
        // generic name reaches it; the direct route replaces registeredName on success.
        if (directByvalProbe) registeredName = wrapperName;
        if (registeredName.empty()) registeredName = defaultRegisteredName;
        bound.name = registeredName;
        bound.isInstanceTemplateWrapper = instanceWrapper;
        for (const auto& [parameterIndex, argumentIndex] : functionPointerCallerSlots)
            if (parameterIndex < bound.params.size() && argumentIndex < arguments.size())
            {
                bound.params[parameterIndex] = arguments[argumentIndex].TypeAndValue;
                if (bound.params[parameterIndex].TypeName.empty())
                    bound.params[parameterIndex].TypeName = "__c_fn_ptr";
                bound.params[parameterIndex].IsFunctionPointer = true;
            }
        for (const auto& [parameterIndex, slotType] : constructionFunctionPointerSlots)
            if (parameterIndex < bound.params.size())
            {
                bound.params[parameterIndex] = slotType;
                if (bound.params[parameterIndex].TypeName.empty())
                    bound.params[parameterIndex].TypeName = "__c_fn_ptr";
                bound.params[parameterIndex].IsFunctionPointer = true;
            }
        RegisterCSignatures({ bound }, selected->file.empty() ? group.headers.front() : selected->file);
        if (closureResultKind != FunctionSymbol::CxxClosureResultKind::None)
            if (auto it = functionTable.find(registeredName); it != functionTable.end())
                for (auto& symbol : it->second)
                    // A repeat request registers the wrapper again: adapt every unadapted copy.
                    if (symbol.External && symbol.UniqueName == wrapperName
                        && symbol.CxxClosureResult == FunctionSymbol::CxxClosureResultKind::None)
                    {
                        if (closureResultKind == FunctionSymbol::CxxClosureResultKind::Value)
                        {
                            if (symbol.Parameters.empty())
                                return noMatch("the closure result adapter has no output slot");
                            symbol.Parameters.pop_back();
                            symbol.ReturnsOwned = true;
                            symbol.ReturnsAlias = false;
                        }
                        else
                        {
                            symbol.ReturnsOwned = false;
                            symbol.ReturnsAlias = true;
                        }
                        symbol.ReturnType = closureResultType;
                        symbol.CxxClosureResult = closureResultKind;
                    }
        bool registered = false;
        if (auto it = functionTable.find(registeredName); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                { registered = true; break; }
        if (!registered) return noMatch("the generated wrapper could not be registered");
        /*
         * A by-value class prvalue argument reaches the wrapper, which moves it into a local before the
         * call. C++ builds it in the callee's parameter; the selected instantiation is called through
         * its address on the by-value ABI instead, as SwitchCxxDirectByValueCall does for free functions.
         * The direct call passes each argument as it is, so it is taken only when each argument has
         * exactly its selected parameter's type, or the call site can perform C++'s conversion itself
         * (directConversion); any other conversion stays in the wrapper, where C++ performs it.
         */
        bool exactParameters = exactSelectedParameters(bound);
        // A probe's later argument that converts stays refused (Test/errors/err_prvarg_deleted_conversion.cb).
        if (directByvalProbe && exactParameters && !convertedSelectedArguments.empty())
        {
            nonExactSelectedArgument = convertedSelectedArguments.front().first;
            exactParameters = false;
        }
        const bool directRouteShape = (ownerType.empty() || instanceWrapper)
            && infixOperator.empty() && braceArguments.empty()
            && scalarBackedParams.empty() && classBackedParams.empty() && !wrapperNeedsInitializerList
            && functionPointerCallerSlots.empty() && !closureArgument
            && closureResultKind == FunctionSymbol::CxxClosureResultKind::None;
        if (directByvalProbe && !exactParameters)
        {
            const std::string className = DisplayCxxClassName(
                arguments[directByvalProbeArgument].TypeAndValue.TypeName);
            if (nonExactSelectedArgument < arguments.size())
            {
                const size_t argumentOffset = instanceWrapper ? 1 : 0;
                error = std::format("C++ function template '{}' converts argument {} at the call, which "
                                    "CFlat cannot do for class '{}' passed by value, and its forwarding "
                                    "wrapper cannot move or copy that class",
                                    lookupName, nonExactSelectedArgument - argumentOffset + 1, className);
            }
            else
                error = std::format("C++ function template '{}' cannot pass class '{}' by value with these "
                                    "arguments: its forwarding wrapper cannot move or copy that class",
                                    lookupName, className);
            return false;
        }
        if (directRouteShape && exactParameters)
        {
            lastCxxFreeWrapperLinkage_ = wrapperName;
            cxxFreeWrapperGroups_[wrapperName] = { group.primary, group.dependencyGroups };
            const std::string beforeSwitch = registeredName;
            if (!SwitchCxxDirectByValueCall(functionName, arguments, registeredName, error,
                                            false, directByvalProbe
                                                ? &directByvalProbeArguments : nullptr,
                                            false, &convertedSelectedArguments))
                return false;
            if (registeredName != beforeSwitch)
                cxxDirectRoutedTemplateWrappers_[wrapperName] = { directByvalProbe, directByvalProbeArguments,
                    directByvalProbe ? arguments[directByvalProbeArgument].TypeAndValue.TypeName : std::string() };
            // A declined probe must not leave the probe wrapper (its prvalue is unreachable) in use.
            if (directByvalProbe && registeredName == beforeSwitch)
            {
                error = std::format("C++ function template '{}' cannot pass class '{}' by value: the direct "
                                    "by-value call is unavailable and its forwarding wrapper cannot move or "
                                    "copy that class",
                                    lookupName, DisplayCxxClassName(
                                        arguments[directByvalProbeArgument].TypeAndValue.TypeName));
                return false;
            }
        }
        else if (directByvalProbe)
        {
            error = std::format("C++ function template '{}' cannot pass class '{}' by value with these "
                                "arguments: its forwarding wrapper cannot move or copy that class",
                                lookupName, DisplayCxxClassName(
                                    arguments[directByvalProbeArgument].TypeAndValue.TypeName));
            return false;
        }
        cxxDeductionWrappers_.insert(wrapperName);
        if (auto* sink = GetSymbolSink())
            sink->Register(SymbolKind::Function, selected->name,
                           selected->file.empty() ? group.headers.front() : selected->file,
                           selected->line, selected->col < 0 ? 0 : selected->col,
                           "template <...> " + selected->name + "(...)");
        std::vector<CxxBraceArgument> backedBraceArguments = braceArguments;
        for (auto& brace : backedBraceArguments)
        {
            auto backed = scalarBackedParams.find(brace.argumentIndex);
            if (backed == scalarBackedParams.end()) continue;
            TypeAndValue elementType;
            llvm::Type* elementTy = MapCTypeToTypeAndValue(backed->second.second, elementType, true)
                ? GetType(elementType) : nullptr;
            if (elementTy == nullptr || (!elementTy->isIntegerTy() && !elementTy->isFloatingPointTy())
                || backed->second.first >= bound.params.size())
            {
                error = std::format("C++ brace-list element type '{}' has no scalar layout",
                                    backed->second.second);
                return false;
            }
            NamedVariable data;
            if (!EmitCxxBraceBacking(brace, elementType, elementTy, bound.params[backed->second.first],
                                     lookupName, "parameter", data, error))
                return false;
            brace.wrapperArguments.clear();
            brace.wrapperArguments.push_back(std::move(data));
        }
        for (auto& brace : backedBraceArguments)
        {
            auto backed = classBackedParams.find(brace.argumentIndex);
            if (backed == classBackedParams.end()) continue;
            TypeAndValue elementType;
            elementType.TypeName = backed->second.second;
            llvm::Type* elementTy = GetType(elementType);
            if (elementTy == nullptr || !elementTy->isSized()
                || backed->second.first >= bound.params.size())
            {
                error = std::format("C++ brace-list element type '{}' has no class layout",
                                    backed->second.second);
                return false;
            }
            const uint64_t align = GetEffectiveAlignmentForType(backed->second.second, elementTy);
            auto* arrayTy = llvm::ArrayType::get(elementTy, brace.elements.size());
            auto* array = AllocaAtEntry(arrayTy, nullptr, "cxx.tpl.brace.array", align);
            std::vector<llvm::Value*> slots;
            slots.reserve(brace.elements.size());
            for (size_t index = 0; index < brace.elements.size(); ++index)
            {
                auto* dst = builder->CreateInBoundsGEP(
                    arrayTy, array, { builder->getInt64(0), builder->getInt64(index) },
                    "cxx.tpl.brace.element");
                NamedVariable& source = brace.elements[index];
                if (!EmitCxxBraceElementToSlot(source, backed->second.second, dst,
                        "into a function-template initializer_list element", error, false))
                    return false;
                slots.push_back(dst);
            }
            if (IsForeignNontrivialCxxClass(backed->second.second))
                for (auto* slot : slots) RegisterOwnedStructTemp(slot, backed->second.second);
            auto* dataPtr = builder->CreateInBoundsGEP(
                arrayTy, array, { builder->getInt64(0), builder->getInt64(0) },
                "cxx.tpl.brace.data");
            NamedVariable data;
            data.TypeAndValue = bound.params[backed->second.first];
            data.TypeAndValue.VariableName.clear();
            data.Primary = dataPtr;
            data.BaseType = dataPtr->getType();
            data.Storage = nullptr;
            data.IsRvalue = true;
            brace.wrapperArguments.clear();
            brace.wrapperArguments.push_back(std::move(data));
        }
        ExpandCxxBraceArguments(arguments, backedBraceArguments);
        return true;
}

/*
 * No slot type (`auto v = f<int>;`): ask clang for the specialization's own type first, as
 * `decltype(&f<int>)`, then bind that type like a slot. An overloaded name has no single type
 * there, and clang's refusal is the answer.
 */
bool LLVMBackend::RequestCxxFunctionTemplateValueType(const std::string& key,
        const std::string& ownerName, const std::string& target,
        const std::vector<size_t>& dependencyGroups, const std::vector<std::string>& explicitArgs,
        const std::string& sourceName,
        std::string& registeredName, std::string& error)
{
        if (explicitArgs.empty()) return false;
        const std::string probeName = std::format("__cflat_tpl_value_type_{:016x}",
                                                  HashWrapperKey(key + "|" + target));
        if (auto known = cxxTemplateValueTypes_.find(probeName); known != cxxTemplateValueTypes_.end())
            return RequestCxxFunctionTemplateValue(key, explicitArgs, known->second, sourceName,
                                                   registeredName, error);
        auto groupIt = cxxFunctionTemplateOwnerGroup_.find(ownerName);
        if (groupIt == cxxFunctionTemplateOwnerGroup_.end()) return false;
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencyGroups);
        if (group.headers.empty()) return false;
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry probe;
        std::string probeError;
        if (!RequestGeneratedCxxWrapper(group, "extern \"C\" __attribute__((weak)) decltype(auto) "
                + probeName + "() { return &" + target + "; }\n", probeName, "TPL_VALUE_TYPE",
                probe, probeError))
        {
            error = probeError.empty() ? std::string("clang refused the specialization") : probeError;
            return false;
        }
        if (!probe.ret.IsFunctionPointer || probe.ret.Rare.get().FuncPtrReturnTypeName.empty()) return false;
        cxxTemplateValueTypes_[probeName] = probe.ret;
        return RequestCxxFunctionTemplateValue(key, explicitArgs, probe.ret, sourceName, registeredName,
                                               error);
}

bool LLVMBackend::RequestCxxFunctionTemplateValue(const std::string& templateName,
                                                  const std::vector<std::string>& explicitArgs,
                                                  const TypeAndValue& functionType,
                                                  const std::string& sourceName,
                                                  std::string& registeredName, std::string& error)
{
        registeredName.clear();
        error.clear();
        if (auto ambiguous = cxxAmbiguousAnonTemplates_.find(templateName);
            ambiguous != cxxAmbiguousAnonTemplates_.end())
        {
            error = ambiguous->second;
            return false;
        }
        std::string key = templateName;
        if (!cxxFunctionTemplates_.contains(key))
            if (const size_t dot = templateName.rfind('.'); dot != std::string::npos)
                key = ResolveCxxFunctionTemplateName(templateName.substr(0, dot),
                                                     templateName.substr(dot + 1));
        auto templatesIt = cxxFunctionTemplates_.find(key);
        if (templatesIt == cxxFunctionTemplates_.end() || templatesIt->second.empty()) return false;
        // A namespace-scope or static member template has a plain address; an instance member
        // template (a bound method) stays refused.
        const cflat_cinterop::RawFunctionTemplate* selected = nullptr;
        for (const auto& candidate : templatesIt->second)
        {
            if (candidate.kind == cflat_cinterop::RawFunctionTemplate::InstanceMember
                || (selected != nullptr && selected->kind != candidate.kind))
                return false;
            if (selected == nullptr) selected = &candidate;
        }
        std::string targetSpelling = selected->cxxSpelling;
        if (selected->kind == cflat_cinterop::RawFunctionTemplate::StaticMember)
        {
            std::string ownerSpelling;
            if (!CxxSpellingForCflatType(selected->owner, ownerSpelling)) return false;
            targetSpelling = ownerSpelling + "::" + selected->memberName;
        }
        std::vector<size_t> dependencyGroups;
        auto addDependency = [&](const std::string& typeName) {
            std::string base = typeName;
            while (!base.empty() && base.back() == '*') base.pop_back();
            if (auto owner = cxxTypeOwnerGroup_.find(base);
                owner != cxxTypeOwnerGroup_.end() && owner->second < cxxImportGroups_.size()
                && std::find(dependencyGroups.begin(), dependencyGroups.end(), owner->second)
                       == dependencyGroups.end())
                dependencyGroups.push_back(owner->second);
        };
        std::string explicitSuffix;
        for (const std::string& arg : explicitArgs)
        {
            std::string spelling;
            if (arg.starts_with("#")) spelling = arg.substr(1);
            else if (!CxxTemplateArgSpellingForCflatType(arg, spelling)) return false;
            else addDependency(arg);
            explicitSuffix += (explicitSuffix.empty() ? "<" : ", ") + spelling;
        }
        if (!explicitSuffix.empty()) explicitSuffix += ">";
        const std::string target = TemplateNameJoin(targetSpelling, explicitSuffix);
        if (functionType.Rare.get().FuncPtrReturnTypeName.empty())
            return RequestCxxFunctionTemplateValueType(key, selected->name, target, dependencyGroups,
                                                       explicitArgs, sourceName, registeredName,
                                                       error);
        if (functionType.FuncPtrVariadic
            || functionType.FuncPtrNoPrototype || functionType.Rare.get().FuncPtrReturnFunctionType != nullptr
            || functionType.FuncPtrReturnOwned || functionType.FuncPtrReturnAlias
            || functionType.FuncPtrReturnConstMask > 0)
            return false;

        // A slot component spells as its C++ type: a primitive or an imported C++ type, by value
        // or through plain pointers. Anything else (views, moves, references, CFlat structs) is
        // not spelled, and the caller keeps its refusal.
        auto spell = [&](const std::string& typeName, bool pointer, int depth,
                         std::string& out) -> bool {
            if (typeName.empty() || typeName.find('*') != std::string::npos) return false;
            if (IsDataStructure(typeName) && !IsCxxRecord(typeName)
                && !IsCxxForeignTypeRegistered(typeName))
                return false;
            if (!CxxSpellingForCflatType(typeName, out)) return false;
            for (int i = 0; i < (pointer ? std::max(depth, 1) : 0); ++i) out += " *";
            addDependency(typeName);
            return true;
        };
        std::string returnSpelling;
        if (!spell(functionType.Rare.get().FuncPtrReturnTypeName, functionType.FuncPtrReturnPointer,
                   functionType.FuncPtrReturnPointerDepth, returnSpelling))
            return false;
        std::vector<std::string> parameterSpellings;
        for (const auto& param : functionType.Rare.get().FuncPtrParams)
        {
            if (param.IsArrayView || param.IsMove || param.IsRvalueRef || param.IsAlias
                || param.IsCxxRefToPointer || param.IsCxxLvalueRef || param.IsPointeeConst
                || param.ConstMask > 0 || param.FunctionTypeSignature != nullptr
                || param.AllocAlignValue != 0)
                return false;
            std::string spelling;
            if (!spell(param.TypeName, param.Pointer, param.PointerDepth, spelling)
                || spelling == "void")
                return false;
            parameterSpellings.push_back(std::move(spelling));
        }
        std::string parameterList, typeList, forwarded;
        for (size_t i = 0; i < parameterSpellings.size(); ++i)
        {
            const std::string separator = i == 0 ? "" : ", ";
            parameterList += separator + parameterSpellings[i] + " p" + std::to_string(i);
            typeList += separator + parameterSpellings[i];
            forwarded += separator + "static_cast<" + parameterSpellings[i] + " &&>(p"
                + std::to_string(i) + ")";
        }
        const std::string wrapperName = std::format(
            "__cflat_tpl_value_{:016x}",
            HashWrapperKey(key + "|" + target + "|" + returnSpelling + "(" + typeList + ")"));
        registeredName = wrapperName;
        if (functionTable.contains(wrapperName)) return true;
        // Initializing the slot-typed pointer is C++'s own selection of the specialization.
        const std::string wrapperSource = "extern \"C\" __attribute__((weak)) " + returnSpelling
            + " " + wrapperName + "(" + parameterList + ") { using __cflat_value_type = "
            + returnSpelling + "(" + typeList + "); __cflat_value_type* __cflat_own = &" + target
            + "; return __cflat_own(" + forwarded + "); }\n";

        auto groupIt = cxxFunctionTemplateOwnerGroup_.find(selected->name);
        if (groupIt == cxxFunctionTemplateOwnerGroup_.end())
        {
            registeredName.clear();
            return false;
        }
        CxxRequestGroup group = MakeCxxRequestGroup(groupIt->second, dependencyGroups);
        if (group.headers.empty())
        {
            registeredName.clear();
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "TPL_VALUE", bound,
                                        wrapperError))
        {
            registeredName.clear();
            error = wrapperError.empty() ? std::string("clang refused the specialization")
                                         : wrapperError;
            return false;
        }
        bound.name = wrapperName;
        RegisterCSignatures({ bound }, selected->file.empty() ? group.headers.front() : selected->file);
        /*
         * Diagnostics name the value as written (`f<int>`), never the wrapper. The value is f<int>'s
         * own symbol (C++ address identity, same ABI); the used wrapper keeps its chunk demanded.
         */
        if (auto it = functionTable.find(wrapperName); it != functionTable.end())
            for (auto& symbol : it->second)
            {
                symbol.SourceName = sourceName;
                if (bound.selectedCalleeSymbol.empty() || symbol.Function == nullptr) continue;
                llvm::Function* forwarder = symbol.Function;
                llvm::Function* own = module->getFunction(bound.selectedCalleeSymbol.get());
                if (own == nullptr)
                {
                    own = llvm::Function::Create(forwarder->getFunctionType(), llvm::Function::ExternalLinkage,
                                                 bound.selectedCalleeSymbol.get(), module.get());
                    own->setAttributes(forwarder->getAttributes());
                    own->setCallingConv(forwarder->getCallingConv());
                }
                else if (own->getFunctionType() != forwarder->getFunctionType())
                    continue;
                llvm::appendToCompilerUsed(*module, { forwarder });
                symbol.Function = own;
                RecordFunctionSymbols(it->first);
            }
        return true;
}

bool LLVMBackend::RequestCxxFreeFunction(const std::string& functionName,
                                         const std::vector<std::string>& explicitArgs,
                                         std::vector<NamedVariable>& arguments,
                                         std::string& registeredName,
                                         std::string& error,
                                         const std::string& infixOperator,
                                         const std::string& infixLhsName,
                                         const std::string& infixRhsName,
                                         bool adlCall,
                                         const std::vector<std::pair<size_t, size_t>>& braceGroups,
                                         const std::string& memberOwnerType)
{
        lastCxxFreeWrapperLinkage_.clear();
        const bool typeDefaultTrailing = !arguments.empty()
            && arguments.back().IsUnboundCxxTypeDefault;
        if (typeDefaultTrailing) arguments.pop_back();
        DecodeThinElementArguments(arguments);
        bool selectedCalleeIsTemplate = false;
        bool hasNontrivialCxxByValueArgument = false;
        // The retry keeps the flag set through the post-processing below, like the wrapper it bound.
        MacroIdentityRestore restore(cxxMacroIdentitySuppressed_);
        const bool macroRetryable = !cxxMacroIdentitySuppressed_
            && HasUnnamedEnumMacroArgument(arguments);
        std::vector<NamedVariable> pristine;
        if (macroRetryable) pristine = arguments;
        if (!RequestCxxFreeFunctionImpl(functionName, explicitArgs, arguments, registeredName, error,
                                        infixOperator, infixLhsName, infixRhsName, adlCall,
                                        braceGroups, memberOwnerType, typeDefaultTrailing,
                                        selectedCalleeIsTemplate, hasNontrivialCxxByValueArgument))
        {
            if (!macroRetryable) return false;
            arguments = std::move(pristine);
            cxxMacroIdentitySuppressed_ = true;
            DropUnnamedEnumMacroIdentity(arguments);
            if (!RequestCxxFreeFunctionImpl(functionName, explicitArgs, arguments, registeredName, error,
                                            infixOperator, infixLhsName, infixRhsName, adlCall,
                                            braceGroups, memberOwnerType, typeDefaultTrailing,
                                            selectedCalleeIsTemplate, hasNontrivialCxxByValueArgument))
                return false;
        }
        if (typeDefaultTrailing)
        {
            if (selectedCalleeIsTemplate)
            {
                error = "'default' needs a known target type here - it takes its value from the destination, and this position supplies none. Write the type explicitly (e.g. 'T x = default;' and use 'x'), or cast the destination.";
                return false;
            }
        }
        JudgeCxxTemplateCallbacks(registeredName, memberOwnerType, arguments);
        if (!infixOperator.empty() || !braceGroups.empty() || !memberOwnerType.empty())
            return true;
        return SwitchCxxDirectByValueCall(functionName, arguments, registeredName, error,
                                          typeDefaultTrailing, nullptr, adlCall, nullptr,
                                          hasNontrivialCxxByValueArgument);
}

std::vector<LLVMBackend::VariadicDiagnostic> LLVMBackend::CxxRequestVariadicDiagnostics(
    const std::vector<NamedVariable>& arguments) const
{
        std::vector<std::string> nonPodMessages;
        for (const auto& group : lastCxxWrapperDiagnosticGroups_)
            if (group.nonPodVarargs) nonPodMessages.push_back(group.message);
        if (nonPodMessages.size() < 2)
        {
            std::vector<std::string> capturedMessages;
            size_t start = 0;
            while (start <= lastCxxWrapperCause_.size())
            {
                const size_t end = lastCxxWrapperCause_.find('\n', start);
                const std::string line = lastCxxWrapperCause_.substr(
                    start, end == std::string::npos ? std::string::npos : end - start);
                if (line.starts_with("cannot pass object of non-trivial type")
                    || line.starts_with("cannot pass non-trivial object of type"))
                    capturedMessages.push_back(line);
                if (end == std::string::npos) break;
                start = end + 1;
            }
            if (capturedMessages.size() > nonPodMessages.size())
                nonPodMessages = std::move(capturedMessages);
        }
        if (nonPodMessages.size() < 2) return {};

        std::vector<size_t> nontrivialArguments;
        std::vector<std::string> nontrivialArgumentSpellings;
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            const std::string aggregate = AggregateVariadicArgumentType(arguments[i]);
            if (!aggregate.empty() && IsForeignNontrivialCxxClass(aggregate))
            {
                std::string spelling;
                if (!CxxSpellingForCflatType(aggregate, spelling)) return {};
                if (spelling.starts_with("::")) spelling.erase(0, 2);
                nontrivialArguments.push_back(i);
                nontrivialArgumentSpellings.push_back(std::move(spelling));
            }
        }
        if (nontrivialArguments.size() != nonPodMessages.size()) return {};

        auto namedType = [](const std::string& message) {
            size_t start = message.find(" of type '");
            if (start != std::string::npos)
                start += std::string(" of type '").size();
            else
            {
                start = message.find(" type '");
                if (start == std::string::npos) return std::string();
                start += std::string(" type '").size();
            }
            const size_t end = message.find('\'', start);
            return end == std::string::npos ? std::string() : message.substr(start, end - start);
        };

        std::vector<VariadicDiagnostic> diagnostics;
        diagnostics.reserve(nonPodMessages.size());
        std::vector<bool> matchedArguments(nontrivialArguments.size(), false);
        for (size_t i = 0; i < nonPodMessages.size(); ++i)
        {
            const std::string messageType = namedType(nonPodMessages[i]);
            if (messageType.empty()) return {};
            size_t matchedIndex = nontrivialArguments.size();
            for (size_t j = 0; j < nontrivialArgumentSpellings.size(); ++j)
                if (nontrivialArgumentSpellings[j] == messageType)
                {
                    if (matchedIndex != nontrivialArguments.size()) return {};
                    matchedIndex = j;
                }
            if (matchedIndex == nontrivialArguments.size() || matchedArguments[matchedIndex]) return {};
            matchedArguments[matchedIndex] = true;
            const NamedVariable& arg = arguments[nontrivialArguments[matchedIndex]];
            VariadicDiagnostic diagnostic;
            diagnostic.message = "clang: " + nonPodMessages[i];
            diagnostic.expectedText = diagnostic.message;
            if (arg.SourceExpressionContext != nullptr
                && arg.SourceExpressionContext->getStart() != nullptr)
            {
                diagnostic.line = arg.SourceExpressionContext->getStart()->getLine();
                diagnostic.column = arg.SourceExpressionContext->getStart()->getCharPositionInLine();
            }
            else if (arg.IdentifierLine > 0)
            {
                diagnostic.line = static_cast<size_t>(arg.IdentifierLine);
                diagnostic.column = static_cast<size_t>(arg.IdentifierColumn);
            }
            else
            {
                diagnostic.line = currentLine;
                diagnostic.column = currentColumn;
            }
            diagnostics.push_back(std::move(diagnostic));
        }
        return diagnostics;
}

bool LLVMBackend::HasNontrivialCxxByValueArgument(const std::string& functionName,
                                                  const std::vector<NamedVariable>& arguments) const
{
    auto signatures = cxxFunctionSignatures_.find(functionName);
    if (signatures == cxxFunctionSignatures_.end()) return false;
    for (const CSigEntry& signature : signatures->second)
        for (size_t i = 0; i < arguments.size() && i < signature.params.size(); ++i)
        {
            const TypeAndValue& parameter = signature.params[i];
            const TypeAndValue& argument = arguments[i].TypeAndValue;
            if (parameter.Pointer || parameter.IsAlias || parameter.IsRvalueRef || parameter.IsCxxRef()
                || argument.Pointer || argument.IsAlias || argument.IsRvalueRef || argument.IsCxxRef())
                continue;
            const std::string parameterType = ResolveTypeAlias(parameter.TypeName);
            const std::string argumentType = ResolveTypeAlias(argument.TypeName);
            if (parameterType == argumentType && IsCxxRecord(parameterType)
                && IsForeignNontrivialCxxClass(parameterType))
                return true;
        }
    return false;
}

/*
 * A C++ by-value class parameter can outlive a generated forwarding wrapper's call expression.
 * ADL calls with a selected callee symbol therefore bypass that wrapper on the C++ by-value ABI.
 * T518 also uses this route when a caller-side early copy must precede a later argument that can
 * mutate the source; that copy becomes the owned prvalue parameter. convertedArguments (index, source
 * is unsigned; set, possibly empty, only on the function-template route) are converted to their
 * parameter's type here, once the call is committed.
 */
bool LLVMBackend::SwitchCxxDirectByValueCall(const std::string& functionName,
                                             std::vector<NamedVariable>& arguments,
                                             std::string& registeredName, std::string& error,
                                             bool typeDefaultTrailing,
                                             const std::vector<size_t>* knownByValueArguments,
                                             bool adlCall,
                                             const std::vector<std::pair<size_t, bool>>* convertedArguments,
                                             bool hasNontrivialCxxByValueArgument)
{
        auto isConverted = [&](size_t i) {
            return convertedArguments != nullptr
                && std::any_of(convertedArguments->begin(), convertedArguments->end(),
                               [&](const auto& entry) { return entry.first == i; });
        };
        if (lastCxxFreeWrapperLinkage_.empty()
            || std::none_of(arguments.begin(), arguments.end(), [&](const NamedVariable& a) {
                   return a.RarePtrs.get().CxxEarlyCopySlot != nullptr
                       || (a.IsCxxPrvalueTemp && a.Storage != nullptr && !a.TypeAndValue.Pointer
                           && IsCxxRecord(a.TypeAndValue.TypeName))
                   || (adlCall && !a.IsCxxDirectConstruction && !a.TypeAndValue.Pointer
                           && IsCxxRecord(a.TypeAndValue.TypeName));
               }))
            return true;
        const std::string linkage = lastCxxFreeWrapperLinkage_;
        const CSigEntry* wrapperSig = nullptr;
        for (const std::string& key : { linkage, registeredName })
            if (auto sigs = cxxFunctionSignatures_.find(key);
                wrapperSig == nullptr && sigs != cxxFunctionSignatures_.end())
                for (auto sig = sigs->second.rbegin(); sig != sigs->second.rend(); ++sig)
                    if (sig->linkageName == linkage)
                    {
                        wrapperSig = &*sig;
                        break;
                    }
        if (wrapperSig == nullptr) return true;
        std::string bindKinds = wrapperSig->paramBindKinds;
        const std::string calleeType = wrapperSig->selectedCalleeType;
        const std::string calleeOwner = wrapperSig->selectedCalleeOwner;
        const std::string calleeTemplateArgs = wrapperSig->selectedCalleeTemplateArgs;
        const std::string calleeSymbol = wrapperSig->selectedCalleeSymbol;
        const std::vector<cflat_cinterop::RawDefaultArg> calleeDefaults = wrapperSig->selectedCalleeDefaults;
        const bool instanceWrapper = wrapperSig->isInstanceTemplateWrapper;
        const size_t argumentOffset = instanceWrapper ? 1 : 0;
        /*
         * CXXCALL: a `move x` bound by reference to a wrapper whose selected callee takes another class
         * BY VALUE (a `W(C&&)` conversion) is built into its early slot instead, at its position; one
         * such argument per call, so a failed retarget leaves every argument as it was.
         */
        size_t retargetIndex = SIZE_MAX;
        {
            size_t open = std::string::npos, close = std::string::npos;
            for (int depth = 0, i = 0; i < static_cast<int>(calleeType.size()); ++i)
            {
                const char c = calleeType[i];
                if (c == '(' && depth++ == 0) open = static_cast<size_t>(i);
                else if (c == ')' && --depth == 0) close = static_cast<size_t>(i);
            }
            std::vector<std::string> spellings;
            if (open != std::string::npos && close != std::string::npos && close > open)
            {
                const std::string list = calleeType.substr(open + 1, close - open - 1);
                int depth = 0;
                size_t start = 0;
                for (size_t i = 0; i <= list.size(); ++i)
                {
                    const char c = i == list.size() ? ',' : list[i];
                    if (c == '<' || c == '(' || c == '[') ++depth;
                    else if ((c == '>' || c == ')' || c == ']') && depth > 0) --depth;
                    else if (c == ',' && depth == 0)
                    {
                        std::string one = list.substr(start, i - start);
                        while (!one.empty() && one.back() == ' ') one.pop_back();
                        spellings.push_back(one);
                        start = i + 1;
                    }
                }
            }
            size_t candidates = 0;
            for (size_t i = argumentOffset; i < arguments.size(); ++i)
            {
                const NamedVariable& a = arguments[i];
                const size_t k = i - argumentOffset;
                if (a.IsCxxDirectConstruction) { candidates = 0; break; }
                if (i >= bindKinds.size() || bindKinds[i] != 'r' || a.RarePtrs.get().CxxEarlyCopySlot == nullptr
                    || !a.IsExplicitMove || a.RarePtrs.get().CxxEarlyCopyJoin != nullptr
                    || cxxEarlyMoveBranches_.count(a.RarePtrs.get().CxxEarlyCopySlot) == 0 || k >= spellings.size()
                    || spellings[k].empty() || spellings[k].back() == '&' || spellings[k].back() == '*')
                    continue;
                ++candidates;
                retargetIndex = i;
            }
            if (candidates != 1) retargetIndex = SIZE_MAX;
            if (retargetIndex != SIZE_MAX) bindKinds[retargetIndex] = 'v';
        }
        // A deferred `?:` / construction argument is flattened into several wrapper parameters.
        auto leaves = [](auto&& self, const NamedVariable& value) -> size_t {
            if (!value.IsCxxDirectConstruction) return 1;
            size_t count = 0;
            for (const NamedVariable& child : value.RareFields.get().CxxDirectConstructionArguments) count += self(self, child);
            return count;
        };
        std::vector<size_t> byValue;
        bool wrapperBuilt = false;
        size_t flat = 0;
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            const size_t index = flat;
            flat += leaves(leaves, arguments[i]);
            wrapperBuilt = wrapperBuilt || arguments[i].IsCxxDirectConstruction;
            const bool selectedByValue = (index < bindKinds.size() && bindKinds[index] == 'v')
                || (knownByValueArguments != nullptr
                    && std::find(knownByValueArguments->begin(), knownByValueArguments->end(), i)
                        != knownByValueArguments->end());
            const bool adlClassByValue = adlCall && !arguments[i].IsCxxDirectConstruction
                && !calleeSymbol.empty() && !calleeOwner.empty()
                && !arguments[i].TypeAndValue.Pointer
                && IsCxxRecord(arguments[i].TypeAndValue.TypeName);
            if (selectedByValue && !isConverted(i)
                && (arguments[i].RarePtrs.get().CxxEarlyCopySlot != nullptr
                    || (arguments[i].IsCxxPrvalueTemp && arguments[i].Storage != nullptr
                        && !arguments[i].TypeAndValue.Pointer
                        && IsCxxRecord(arguments[i].TypeAndValue.TypeName))
                    || adlClassByValue))
                byValue.push_back(i);
        }
        std::string noDtorByValueBindingPattern;
        flat = 0;
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            const NamedVariable& argument = arguments[i];
            const bool selectedByValue = (flat < bindKinds.size() && bindKinds[flat] == 'v')
                || (knownByValueArguments != nullptr
                    && std::find(knownByValueArguments->begin(), knownByValueArguments->end(), i)
                        != knownByValueArguments->end());
            if (selectedByValue && !isConverted(i) && !argument.TypeAndValue.Pointer
                && IsCxxRecord(argument.TypeAndValue.TypeName)
                && !IsCxxTriviallyCopyableRecord(argument.TypeAndValue.TypeName))
            {
                if (HasTrivialCxxDtor(argument.TypeAndValue.TypeName))
                {
                    const bool inPlace = !argument.IsCxxDirectConstruction
                        && (argument.RarePtrs.get().CxxEarlyCopySlot != nullptr
                            || (argument.IsRvalue && argument.IsCxxPrvalueTemp
                                && argument.Storage != nullptr));
                    if (!noDtorByValueBindingPattern.empty())
                        noDtorByValueBindingPattern.push_back(',');
                    noDtorByValueBindingPattern += std::to_string(i);
                    noDtorByValueBindingPattern.push_back(inPlace ? 'I' : 'C');
                }
            }
            flat += leaves(leaves, argument);
        }
        auto clearMarkers = [&] {
            for (NamedVariable& a : arguments)
            {
                if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
                if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopyJoin = nullptr;
                if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
                a.CxxEarlyCopyRequiredByLaterWrite = false;
                a.CxxEarlyCopyHeuristicByLaterCall = false;
            }
        };
        if (byValue.empty())
        {
            // Reference selections keep the object; the copies stay unconstructed.
            for (NamedVariable& a : arguments)
            {
                if (a.RarePtrs.get().CxxEarlyCopySlot != nullptr)
                {
                    if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopySlot = nullptr;
                    if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopyJoin = nullptr;
                    if (a.RarePtrs.engaged()) a.RarePtrs.mut().CxxEarlyCopyDecision = nullptr;
                    a.CxxEarlyCopyRequiredByLaterWrite = false;
                }
                a.CxxEarlyCopyHeuristicByLaterCall = false;
            }
            return true;
        }
        const bool hasRequiredNontrivialEarlyCopyByValue = std::any_of(byValue.begin(), byValue.end(), [&](size_t i) {
            return arguments[i].RarePtrs.get().CxxEarlyCopySlot != nullptr
                && arguments[i].CxxEarlyCopyRequiredByLaterWrite;
        });
        // REFCALL: an early-moved `move x` that cannot take its slot keeps master's late move, never a refusal.
        const bool hasRequiredEarlyCopyRefusal = std::any_of(byValue.begin(), byValue.end(), [&](size_t i) {
            return arguments[i].RarePtrs.get().CxxEarlyCopySlot != nullptr
                && arguments[i].CxxEarlyCopyRequiredByLaterWrite && !arguments[i].IsExplicitMove;
        });
        const bool hasHeuristicEarlyCopyByValue = std::any_of(byValue.begin(), byValue.end(), [&](size_t i) {
            return arguments[i].RarePtrs.get().CxxEarlyCopySlot != nullptr
                && arguments[i].CxxEarlyCopyHeuristicByLaterCall;
        });
        // A prvalue built for the call is elided into its parameter with the defaults built at the
        // call site (function-template and unbound free routes alike).
        const bool hasElidedPrvalueByValue = std::any_of(byValue.begin(), byValue.end(), [&](size_t i) {
                   return arguments[i].RarePtrs.get().CxxEarlyCopySlot == nullptr && arguments[i].IsCxxPrvalueTemp;
               });
        const size_t first = byValue.front();
        auto refuse = [&](const std::string& reason) {
            // A probe wrapper's prvalue is never built, so the wrapper must not be used: refuse with an error.
            if (knownByValueArguments != nullptr)
            {
                error = std::format("C++ function template '{}' cannot pass class '{}' by value: {}, and its "
                                    "forwarding wrapper cannot move or copy that class",
                                    functionName, DisplayCxxClassName(arguments[first].TypeAndValue.TypeName),
                                    reason);
                clearMarkers();
                return false;
            }
            if (!hasRequiredEarlyCopyRefusal)
            {
                // Trivial snapshots can pass through the wrapper when the selected callee takes
                // them by value; reference bindings keep the original storage.
                for (size_t i = 0; i < arguments.size(); ++i)
                {
                    NamedVariable& a = arguments[i];
                    if (a.RarePtrs.get().CxxEarlyCopyDecision == nullptr) continue;
                    if (a.CxxEarlyCopyHeuristicByLaterCall && !a.CxxEarlyCopyRequiredByLaterWrite
                        && a.RarePtrs.get().CxxEarlyCopySlot != nullptr)
                    {
                        a.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(false));
                        continue;
                    }
                    if (a.RarePtrs.get().CxxEarlyCopySlot == nullptr)
                        a.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(
                            i < bindKinds.size() && bindKinds[i] == 'v'));
                }
                clearMarkers();
                return true;
            }
            error = std::format("argument {} of C++ '{}' initializes a by-value '{}' parameter, which C++ "
                                "copies before the later arguments run; this call cannot make that copy "
                                "in place because {}, so copy it into a local first and pass that",
                                first + 1 - argumentOffset, functionName,
                                DisplayTypeNameForDiagnostic(arguments[first].TypeAndValue.TypeName), reason);
            clearMarkers();
            return false;
        };
        if (wrapperBuilt)
            return refuse("another argument is a '?:' or construction that only the call's wrapper can build");
        if (calleeType.empty())
            return refuse("the selected callee is not a plain function whose address can be taken");
        if (arguments.size() < argumentOffset)
            return refuse("the member call has no receiver");
        const size_t explicitArgumentCount = arguments.size() - argumentOffset;
        if (calleeDefaults.size() < explicitArgumentCount)
            return refuse("the selected callee is variadic");
        // Non-constant defaults are evaluated at the call site, after the explicit arguments, as C++ does.
        bool hasCallSiteDefault = false;
        for (size_t k = explicitArgumentCount; k < calleeDefaults.size(); ++k)
        {
            if (typeDefaultTrailing && k == explicitArgumentCount) continue;
            const auto& def = calleeDefaults[k];
            if (hasNontrivialCxxByValueArgument && def.crossNamespaceGlvalueReference)
            {
                error = std::format("C++ function '{}' has a cross-namespace glvalue reference default; "
                                    "cflat cannot pass its nontrivial class argument by value",
                                    functionName);
                clearMarkers();
                return false;
            }
            const bool canReadScalarDefault = (hasRequiredNontrivialEarlyCopyByValue
                || hasHeuristicEarlyCopyByValue || hasElidedPrvalueByValue)
                && def.kind == "nonconst_scalar"
                && std::count(def.value.begin(), def.value.end(), '\x1f') == 2;
            // A class default carries its initializer (scope, expression); a scalar one has none.
            const bool canBuildClassDefault = hasElidedPrvalueByValue && def.kind == "nonconst"
                && std::count(def.value.begin(), def.value.end(), '\x1f') == 1;
            if (def.kind.empty() || def.kind == "unsupported"
                || (def.kind == "nonconst" && !canBuildClassDefault)
                || (def.kind == "nonconst_scalar" && !canReadScalarDefault))
                return refuse(std::format("default argument {} of the selected callee is not a constant", k + 1));
            hasCallSiteDefault = hasCallSiteDefault || def.kind == "nonconst" || def.kind == "nonconst_scalar";
        }
        const bool evaluateCallSiteDefaults = hasRequiredNontrivialEarlyCopyByValue
            || (hasElidedPrvalueByValue && hasCallSiteDefault);
        // An operator's selected callee (a hidden friend has no spelling) is called by its symbol;
        // clang's selection says whether it is one, never the call's name.
        const std::string calleeOperator = wrapperSig->selectedCalleeOperator;
        const bool symbolNamed = !calleeOperator.empty();
        if (symbolNamed && wrapperSig->selectedCalleeSymbol.empty())
            return refuse("the selected callee has no external symbol");
        auto owner = cxxFreeWrapperGroups_.find(linkage);
        if (owner == cxxFreeWrapperGroups_.end())
            return refuse("the call's C++ import group is not known");
        std::string cxxBase = functionName;
        for (size_t pos = 0; (pos = cxxBase.find('.', pos)) != std::string::npos; pos += 2)
            cxxBase.replace(pos, 1, "::");
        std::string receiverSpelling;
        std::string ownerSpelling;
        std::string calleeOwnerSpelling;
        uint64_t receiverAdjustment = 0;
        if (instanceWrapper)
        {
            if (arguments.empty() || wrapperSig->selectedCalleeSymbol.empty())
                return refuse("the selected member callee has no external symbol");
            const NamedVariable& receiver = arguments.front();
            std::string receiverType = receiver.TypeAndValue.TypeName;
            if (receiverType.empty() && !wrapperSig->params.empty())
                receiverType = wrapperSig->params.front().TypeName;
            if (receiverType.empty() || !CxxSpellingForCflatType(receiverType, ownerSpelling))
                return refuse("the member receiver has no C++ spelling");
            uint64_t baseOffset = 0;
            // The selected declaration can be on this exact class-template specialization: it is spelled
            // as the receiver (its canonical owner name may have no CFlat record) and needs no adjustment.
            if (wrapperSig->selectedCalleeOwnerIsReceiver)
                calleeOwnerSpelling = ownerSpelling;
            else
            {
                if (calleeOwner.empty() || !CxxSpellingForCflatType(calleeOwner, calleeOwnerSpelling))
                    return refuse("the selected member callee has no declaring class");
                std::string baseOwnerType = calleeOwner;
                TypeAndValue mappedOwner;
                if (MapCTypeToTypeAndValue(calleeOwnerSpelling, mappedOwner, true)
                    && !mappedOwner.TypeName.empty())
                    baseOwnerType = ResolveTypeAlias(mappedOwner.TypeName);
                bool inaccessibleBase = false;
                if (!FindCxxBaseOffset(receiverType, baseOwnerType, baseOffset, inaccessibleBase))
                    return refuse("the selected member is not in a fixed non-virtual base subobject");
            }
            receiverAdjustment = baseOffset;
            receiverSpelling = ownerSpelling;
            if (CxxConstReceiverKind(receiver) != 0) receiverSpelling = "const " + receiverSpelling;
            if (receiver.TypeAndValue.Pointer) receiverSpelling += " *";
            else receiverSpelling += IsCxxObjectRvalue(receiver) ? " &&" : " &";
        }
        const bool adlSymbol = adlCall && !calleeSymbol.empty() && !calleeOwner.empty();
        const bool adlTemplateSymbol = adlSymbol && !calleeTemplateArgs.empty();
        const std::string directKey = instanceWrapper
            ? std::format("{}{}|{}|{}|{}|{}|{}", cxxBase, calleeTemplateArgs, calleeType,
                          owner->second.first, receiverSpelling, calleeOwnerSpelling,
                          wrapperSig->selectedCalleeSymbol)
            : std::format("{}{}|{}|{}|{}", cxxBase, calleeTemplateArgs, calleeType,
                          owner->second.first, adlSymbol ? calleeSymbol : std::string());
        std::string directKeyWithNoDtorBinding = directKey;
        if (!noDtorByValueBindingPattern.empty())
            directKeyWithNoDtorBinding += "|NDTOR_INDIRECT|" + noDtorByValueBindingPattern;
        // The retargeted parameter is built in place: its class needs no CFlat copy or move.
        if (retargetIndex != SIZE_MAX)
            directKeyWithNoDtorBinding += "|INPLACE|" + std::to_string(retargetIndex);
        const std::string name = std::format("__cflat_byval_{:016x}",
                                             HashWrapperKey(directKeyWithNoDtorBinding));
        const std::string getter = name + "_fp";
        bool known = false;
        if (auto fit = functionTable.find(name); fit != functionTable.end())
            for (const auto& symbol : fit->second)
                known = known || (symbol.External && symbol.UniqueName == name);
        if (!known)
        {
            CxxRequestGroup group = MakeCxxRequestGroup(owner->second.first, owner->second.second);
            if (group.headers.empty()) return refuse("the call's C++ import group is not known");
            CxxRequestGroupScope groupScope(*this, &group);
            std::string source;
            if (instanceWrapper)
            {
                std::string memberType;
                std::string memberQualifiers;
                if (!SplitCxxMethodQualifiers(calleeType, memberType, memberQualifiers))
                    return refuse("the selected member type cannot be called through its ABI");
                size_t open = std::string::npos;
                for (int depth = 0, i = static_cast<int>(memberType.size()) - 1; i >= 0; --i)
                {
                    if (memberType[i] == ')') ++depth;
                    else if (memberType[i] == '(' && --depth == 0)
                    { open = static_cast<size_t>(i); break; }
                }
                if (open == std::string::npos)
                    return refuse("the selected member type cannot be called through its ABI");
                const std::string memberParameters = memberType.substr(open + 1,
                    memberType.size() - open - 2);
                std::string directType = memberType.substr(0, open) + "(" + receiverSpelling;
                if (!memberParameters.empty() && memberParameters != "void")
                    directType += ", " + memberParameters;
                directType += ")";
                const size_t memberSeparator = cxxBase.rfind("::");
                const std::string memberName = memberSeparator == std::string::npos
                    ? cxxBase : cxxBase.substr(memberSeparator + 2);
                const std::string memberTarget = calleeOwnerSpelling + "::" + memberName;
                /*
                 * The getter value-uses a member pointer typed with the selected member's own
                 * (cv/ref-qualified) function type, so clang picks that overload and the demand pass
                 * emits it; a non-virtual member pointer's first word is the function address.
                 */
                source = "using " + name + "_t = " + directType + ";\n"
                    + "using " + name + "_m = " + calleeType + ";\n"
                    + "extern \"C\" " + name + "_t " + name + ";\n"
                    + "extern \"C\" __attribute__((weak)) void* " + getter + "() { " + name + "_m "
                    + calleeOwnerSpelling + "::* member = &"
                    + memberTarget + calleeTemplateArgs + "; void* address = nullptr; "
                    + "__builtin_memcpy(&address, &member, sizeof(address)); return address; }\n";
            }
            else
            {
                source = "using " + name + "_t = " + calleeType + ";\n";
                if (adlSymbol && !symbolNamed && !adlTemplateSymbol
                    && !calleeOwner.starts_with("::std::"))
                {
                    const size_t separator = calleeOwner.rfind("::");
                    const std::string calleeName = separator == std::string::npos
                        ? calleeOwner : calleeOwner.substr(separator + 2);
                    std::string calleeNamespace = separator == std::string::npos
                        ? std::string() : calleeOwner.substr(0, separator);
                    if (calleeNamespace.starts_with("::")) calleeNamespace.erase(0, 2);
                    if (!calleeName.empty() && calleeName.find("::") == std::string::npos)
                    {
                        const std::string declaration = name + "_t " + calleeName + ";\n";
                        source += calleeNamespace.empty() ? declaration
                            : "namespace " + calleeNamespace + " { " + declaration + " }\n";
                    }
                }
                source += "extern \"C\" " + name + "_t " + name + ";\n";
                if (adlTemplateSymbol && !symbolNamed)
                {
                    size_t parameterOpen = std::string::npos;
                    int angleDepth = 0;
                    int parenDepth = 0;
                    for (size_t i = 0; i < calleeType.size(); ++i)
                    {
                        if (calleeType[i] == '<') ++angleDepth;
                        else if (calleeType[i] == '>' && angleDepth > 0) --angleDepth;
                        else if (calleeType[i] == '(')
                        {
                            if (angleDepth == 0 && parenDepth == 0)
                            {
                                parameterOpen = i;
                                break;
                            }
                            ++parenDepth;
                        }
                        else if (calleeType[i] == ')' && parenDepth > 0)
                            --parenDepth;
                    }
                    if (parameterOpen == std::string::npos)
                        return refuse("the selected template parameter list cannot be named");
                    angleDepth = 0;
                    parenDepth = 0;
                    size_t parameterClose = std::string::npos;
                    for (size_t i = parameterOpen; i < calleeType.size(); ++i)
                    {
                        if (calleeType[i] == '<') ++angleDepth;
                        else if (calleeType[i] == '>' && angleDepth > 0) --angleDepth;
                        else if (calleeType[i] == '(') ++parenDepth;
                        else if (calleeType[i] == ')' && --parenDepth == 0)
                        {
                            parameterClose = i;
                            break;
                        }
                    }
                    if (parameterClose == std::string::npos)
                        return refuse("the selected template parameter list cannot be named");
                    const std::string parameterList = calleeType.substr(
                        parameterOpen + 1, parameterClose - parameterOpen - 1);
                    std::vector<std::string> parameterTypes;
                    if (!parameterList.empty() && parameterList != "void")
                    {
                        angleDepth = 0;
                        parenDepth = 0;
                        int bracketDepth = 0;
                        size_t start = 0;
                        for (size_t i = 0; i <= parameterList.size(); ++i)
                        {
                            const char c = i == parameterList.size() ? ',' : parameterList[i];
                            if (c == '<') ++angleDepth;
                            else if (c == '>' && angleDepth > 0) --angleDepth;
                            else if (c == '(') ++parenDepth;
                            else if (c == ')' && parenDepth > 0) --parenDepth;
                            else if (c == '[') ++bracketDepth;
                            else if (c == ']' && bracketDepth > 0) --bracketDepth;
                            if (c == ',' && angleDepth == 0 && parenDepth == 0 && bracketDepth == 0)
                            {
                                parameterTypes.push_back(parameterList.substr(start, i - start));
                                start = i + 1;
                            }
                        }
                    }
                    const size_t calleeSeparator = calleeOwner.rfind("::");
                    const std::string calleeName = calleeSeparator == std::string::npos
                        ? calleeOwner : calleeOwner.substr(calleeSeparator + 2);
                    if (calleeName.empty())
                        return refuse("the selected template has no callable name");
                    const std::string demandName = name + "_demand";
                    std::string demandParameters;
                    std::string demandArguments;
                    for (size_t i = 0; i < parameterTypes.size(); ++i)
                    {
                        if (i != 0)
                        {
                            demandParameters += ", ";
                            demandArguments += ", ";
                        }
                        const std::string parameter = "p" + std::to_string(i);
                        demandParameters += parameterTypes[i] + " " + parameter;
                        demandArguments += "static_cast<decltype(" + parameter + ") &&>(" + parameter + ")";
                    }
                    source += "static void " + demandName + "(" + demandParameters + ") { (void)"
                        + calleeName + calleeTemplateArgs + "(" + demandArguments + "); }\n"
                        + "extern \"C\" __attribute__((weak)) void* " + getter
                        + "() { return reinterpret_cast<void*>(&" + demandName + "); }\n";
                }
                else if (!symbolNamed)
                {
                    const std::string addressTarget = adlSymbol
                        ? calleeOwner : cxxBase + calleeTemplateArgs;
                    source += "extern \"C\" __attribute__((weak)) void* " + getter + "() { return reinterpret_cast<void*>("
                        + "static_cast<" + name + "_t*>(&" + addressTarget + ")); }\n";
                }
                else
                {
                    // The call targets the symbol; the getter keeps k, whose ADL call reaches the selected
                    // operator, so the demand pass emits its inline definition.
                    if (calleeOperator != "<<" && calleeOperator != ">>")
                        return refuse("the selected operator has no by-address form");
                    const std::string& op = calleeOperator;
                    source += "template <class> struct " + name + "_k;\n"
                        + "template <class R, class... A, bool N> struct " + name + "_k<R(A...) noexcept(N)> {\n"
                        + "    static R k(A... a) { return (... " + op + " static_cast<A&&>(a)); }\n};\n"
                        + "extern \"C\" __attribute__((weak)) void* " + getter + "() { return reinterpret_cast<void*>("
                        + "&" + name + "_k<" + name + "_t>::k); }\n";
                }
            }
            CSigEntry direct;
            std::string requestError;
            if (!RequestGeneratedCxxWrapper(group, source, name, "BYVAL", direct, requestError))
            {
                const std::string cause = CxxFirstDiagnosticLine(lastCxxWrapperCause_);
                return refuse("the selected callee's address cannot be taken"
                              + (cause.empty() ? std::string() : " (clang: " + cause + ")"));
            }
            direct.defaultArgs = calleeDefaults;
            direct.name = name;
            bool indirectNoDtorByValueAbi = direct.abi.valid;
            bool foundNoDtorByValueAbi = false;
            flat = 0;
            for (size_t i = 0; i < arguments.size(); ++i)
            {
                const NamedVariable& argument = arguments[i];
                const bool selectedByValue = (flat < bindKinds.size() && bindKinds[flat] == 'v')
                    || (knownByValueArguments != nullptr
                        && std::find(knownByValueArguments->begin(), knownByValueArguments->end(), i)
                            != knownByValueArguments->end());
                if (selectedByValue && !isConverted(i) && !argument.TypeAndValue.Pointer
                    && IsCxxRecord(argument.TypeAndValue.TypeName)
                    && !IsCxxTriviallyCopyableRecord(argument.TypeAndValue.TypeName)
                    && HasTrivialCxxDtor(argument.TypeAndValue.TypeName))
                {
                    foundNoDtorByValueAbi = true;
                    const size_t abiIndex = i;
                    if (!direct.abi.valid || abiIndex >= direct.abi.params.size())
                        indirectNoDtorByValueAbi = false;
                    else
                    {
                        const int kind = direct.abi.params[abiIndex].kind;
                        const bool indirectSlot = kind == cflat_cinterop::RawAbiSlot::Indirect
                            || kind == cflat_cinterop::RawAbiSlot::IndirectAliased;
                        indirectNoDtorByValueAbi = indirectNoDtorByValueAbi && indirectSlot;
                    }
                }
                flat += leaves(leaves, argument);
            }
            direct.allowsDirectNontrivialByValue = knownByValueArguments != nullptr
                || (indirectNoDtorByValueAbi && foundNoDtorByValueAbi);
            if (retargetIndex != SIZE_MAX && !direct.allowsDirectNontrivialByValue
                && retargetIndex < direct.params.size())
            {
                CSigEntry probe = direct;
                probe.params[retargetIndex].Pointer = true;
                direct.allowsDirectNontrivialByValue = !RejectCxxRecordByValue(probe);
            }
            RegisterCSignatures({ direct }, group.headers.front());
            known = false;
            if (auto fit = functionTable.find(name); fit != functionTable.end())
                for (const auto& symbol : fit->second)
                    known = known || (symbol.External && symbol.UniqueName == name);
            if (!known) return refuse("the selected callee could not be registered");
        }
        cxxDirectCalleeGetters_[name] = getter;
        if (instanceWrapper && receiverAdjustment != 0)
            cxxDirectCalleeThisAdjust_[name] = receiverAdjustment;
        if (symbolNamed || adlTemplateSymbol)
            cxxDirectCalleeSymbols_[name] = wrapperSig->selectedCalleeSymbol;
        const FunctionSymbol* directSymbol = nullptr;
        if (auto directFunctions = functionTable.find(name); directFunctions != functionTable.end())
            for (const FunctionSymbol& symbol : directFunctions->second)
                if (symbol.External && symbol.UniqueName == name)
                {
                    directSymbol = &symbol;
                    break;
                }
        if (directSymbol == nullptr) return refuse("the selected callee could not be registered");
        if (retargetIndex != SIZE_MAX
            && (retargetIndex >= directSymbol->Parameters.size()
                || !RetargetCxxEarlyMoveSlot(arguments[retargetIndex], directSymbol->Parameters[retargetIndex], false)))
            return refuse("the moved argument cannot be converted into its parameter in place");
        if (typeDefaultTrailing)
        {
            const size_t index = explicitArgumentCount;
            if (index >= directSymbol->Parameters.size())
                return refuse("the selected callee has no parameter for the type-default argument");
            const TypeAndValue& parameter = directSymbol->Parameters[index];
            const bool referenceTarget = parameter.IsCxxRef() || parameter.IsRvalueRef;
            TypeAndValue valueType = parameter;
            valueType.VariableName.clear();
            valueType.IsAlias = false;
            valueType.IsRvalueRef = false;
            valueType.DropCxxRef();
            if (referenceTarget)
            {
                valueType.Pointer = parameter.IsCxxRefToPointer;
                if (!valueType.Pointer) valueType.PointerDepth = 0;
                valueType.IsCxxRefToPointer = false;
            }
            llvm::Type* valueTy = GetType(valueType);
            if (valueTy == nullptr)
                return refuse("the selected parameter's type default has no supported C++ type");
            NamedVariable value;
            value.TypeAndValue = parameter;
            value.TypeAndValue.VariableName.clear();
            value.IsDefaultArgument = true;
            value.IsRvalue = true;
            llvm::Value* defaultValue = nullptr;
            llvm::AllocaInst* defaultSlot = nullptr;
            if (valueTy->isPointerTy())
                defaultValue = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(valueTy));
            else if (valueTy->isStructTy() && IsCxxRecord(valueType.TypeName))
            {
                std::string ctorError;
                TryBindCxxImplicitDefaultCtor(valueType.TypeName, ctorError);
                const CxxClassInfo::Structor* ctor = FindCxxDefaultCtor(valueType.TypeName);
                if (ctor == nullptr) return refuse("the selected parameter's type has no C++ default constructor");
                defaultSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                    AllocaAtEntry(valueTy, nullptr, "cxx.default.argument"));
                if (defaultSlot == nullptr || !EmitCxxStructorCall(valueType.TypeName, *ctor, defaultSlot, {}))
                    return refuse("the selected parameter's C++ default constructor cannot be called");
                defaultValue = builder->CreateLoad(valueTy, defaultSlot, "cxx.default.argument.value");
                value.IsCxxPrvalueTemp = true;
                RegisterOwnedStructTemp(defaultSlot, valueType.TypeName);
            }
            else if (valueTy->isIntegerTy())
                defaultValue = llvm::ConstantInt::get(valueTy, 0);
            else if (valueTy->isFloatingPointTy())
                defaultValue = llvm::ConstantFP::get(valueTy, 0.0);
            else
                return refuse("the selected parameter's type default cannot be materialized for direct dispatch");
            if (referenceTarget)
            {
                if (defaultSlot == nullptr)
                {
                    defaultSlot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
                        AllocaAtEntry(valueTy, nullptr, "cxx.default.argument.ref"));
                    if (defaultSlot == nullptr)
                        return refuse("the selected parameter's type default cannot be stored for reference binding");
                    builder->CreateStore(defaultValue, defaultSlot);
                }
                value.Primary = defaultSlot;
                value.BaseType = defaultSlot->getType();
                value.Storage = defaultSlot;
            }
            else
            {
                value.Primary = defaultValue;
                value.BaseType = valueTy;
                value.Storage = defaultSlot;
            }
            arguments.push_back(std::move(value));
        }
        // C++ converts these arguments into their parameters; the direct call takes values as they are.
        // Checked here, emitted before the defaults: C++ initializes them before any default runs.
        std::vector<TypeAndValue> targets;
        if (convertedArguments != nullptr)
            for (const auto& [index, sourceUnsigned] : *convertedArguments)
            {
                if (index >= arguments.size() || index >= directSymbol->Parameters.size())
                    return refuse("a converted argument has no matching parameter");
                const NamedVariable& a = arguments[index];
                TypeAndValue target = directSymbol->Parameters[index];
                target.VariableName.clear();
                llvm::Type* to = GetType(target);
                uint64_t offset = 0;
                bool inaccessible = false;
                const bool arithmetic = to != nullptr && (to->isIntegerTy() || to->isFloatingPointTy())
                    && a.Primary != nullptr
                    && (a.Primary->getType()->isIntegerTy() || a.Primary->getType()->isFloatingPointTy());
                const bool slice = to != nullptr && to->isStructTy() && a.Primary != nullptr
                    && !arithmetic && IsCxxTriviallyCopyableRecord(target.TypeName)
                    && FindCxxBaseOffset(a.TypeAndValue.TypeName, target.TypeName, offset, inaccessible)
                    && !inaccessible;
                if (!arithmetic && !slice)
                    return refuse("a converted argument does not match its parameter's type");
                targets.push_back(std::move(target));
            }
        struct DefaultPlan
        {
            TypeAndValue parameter;
            const FunctionSymbol* helper = nullptr;
            llvm::Value* constant = nullptr;
            bool record = false;
        };
        std::vector<DefaultPlan> plans;
        if (evaluateCallSiteDefaults)
        {
            CxxRequestGroup defaultGroup = MakeCxxRequestGroup(owner->second.first, owner->second.second);
            CxxRequestGroupScope defaultGroupScope(*this, &defaultGroup);
            // Every helper is registered and every type checked before any code is emitted, so a
            // refusal leaves the wrapper call as it was.
            for (size_t k = explicitArgumentCount + (typeDefaultTrailing ? 1 : 0);
                 k < calleeDefaults.size(); ++k)
            {
                const auto& def = calleeDefaults[k];
                if (k + argumentOffset >= directSymbol->Parameters.size())
                    return refuse("a selected default has no matching parameter");
                DefaultPlan plan;
                plan.parameter = directSymbol->Parameters[k + argumentOffset];
                plan.parameter.VariableName.clear();
                if (def.kind != "nonconst_scalar" && def.kind != "nonconst")
                {
                    plan.constant = MaterializeCxxDefaultArgument(def, plan.parameter);
                    if (plan.constant == nullptr)
                        return refuse("a selected default cannot be materialized for direct dispatch");
                    plans.push_back(std::move(plan));
                    continue;
                }
                // nonconst_scalar: scope, type, expression; nonconst (a class): scope, expression.
                plan.record = def.kind == "nonconst";
                const size_t first = def.value.find('\x1f');
                const size_t second = first == std::string::npos || plan.record
                    ? std::string::npos : def.value.find('\x1f', first + 1);
                if (first == std::string::npos || (!plan.record && second == std::string::npos))
                    return refuse("a selected default cannot be evaluated at the call site");
                std::string scope = def.value.substr(0, first);
                const bool anonymousScope = !scope.empty() && scope.back() == '\x1e';
                if (anonymousScope) scope.pop_back();
                std::string type;
                std::string expression;
                if (plan.record)
                {
                    const bool classReference = (plan.parameter.IsCxxRef() || plan.parameter.IsRvalueRef)
                        && plan.parameter.Pointer && !plan.parameter.IsCxxRefToPointer;
                    TypeAndValue objectType = plan.parameter;
                    objectType.VariableName.clear();
                    objectType.IsAlias = false;
                    objectType.IsRvalueRef = false;
                    objectType.IsCxxRefToPointer = false;
                    objectType.DropCxxRef();
                    if (classReference)
                    {
                        objectType.Pointer = false;
                        objectType.PointerDepth = 0;
                        objectType.ElemPointer = false;
                    }
                    expression = def.value.substr(first + 1);
                    if ((plan.parameter.Pointer && !classReference) || objectType.Pointer
                        || !IsCxxRecord(objectType.TypeName)
                        || !CxxSpellingForCflatType(objectType.TypeName, type))
                        return refuse("a selected class default cannot be built at the call site");
                }
                else
                {
                    type = def.value.substr(first + 1, second - first - 1);
                    expression = def.value.substr(second + 1);
                }
                if (type.empty() || expression.empty())
                    return refuse("a selected default cannot be evaluated at the call site");
                const std::string helper = std::format("__cflat_byval_default_{:016x}",
                    HashWrapperKey(name + "|" + std::to_string(k) + "|" + def.value));
                bool helperKnown = false;
                if (auto existing = functionTable.find(helper); existing != functionTable.end())
                    for (const FunctionSymbol& symbol : existing->second)
                        helperKnown = helperKnown || (symbol.External && symbol.UniqueName == helper);
                if (!helperKnown)
                {
                    const std::string impl = helper + "_impl";
                    // Spelled through an alias: a declarator type (function or array pointer) cannot
                    // precede a function name.
                    const std::string alias = helper + "_type";
                    std::string source = "using " + alias + " = " + type + ";\n";
                    if (!scope.empty()) source += "namespace " + scope + " { ";
                    if (anonymousScope) source += "namespace { ";
                    source += "static ::" + alias + " " + impl + "() { return " + expression + "; }";
                    if (anonymousScope) source += " }";
                    if (!scope.empty()) source += " }";
                    const std::string implCall = scope.empty() ? "::" + impl + "()" : "::" + scope + "::" + impl + "()";
                    // A class default is built in the caller's slot: the call elides it into the parameter.
                    if (plan.record)
                        source += "\nextern \"C\" __attribute__((weak)) void " + helper + "(void* slot) { ::new (slot) "
                            + alias + "(" + implCall + "); }\n";
                    else
                        source += "\nextern \"C\" __attribute__((weak)) " + alias + " " + helper + "() { return "
                            + implCall + "; }\n";

                    CSigEntry defaultValue;
                    std::string defaultError;
                    if (!RequestGeneratedCxxWrapper(defaultGroup, source, helper, "BYVAL_DEFAULT_VALUE",
                                                    defaultValue, defaultError))
                        return refuse("a selected default cannot be registered");
                    RegisterCSignatures({ defaultValue }, defaultGroup.headers.front());
                }
                if (auto registered = functionTable.find(helper); registered != functionTable.end())
                    for (const FunctionSymbol& symbol : registered->second)
                        if (symbol.External && symbol.UniqueName == helper)
                        {
                            plan.helper = &symbol;
                            break;
                        }
                llvm::Function* function = plan.helper != nullptr ? plan.helper->Function : nullptr;
                const bool shaped = function != nullptr
                    && (plan.record
                        ? function->arg_size() == 1 && function->getArg(0)->getType()->isPointerTy()
                            && function->getReturnType()->isVoidTy()
                        : plan.helper->Parameters.empty() && function->arg_size() == 0
                            && function->getReturnType() == GetType(plan.parameter));
                if (!shaped)
                    return refuse("a selected default has no callable value helper");
                plans.push_back(std::move(plan));
            }
        }
        for (size_t k = 0; convertedArguments != nullptr && k < convertedArguments->size(); ++k)
        {
            const auto& [index, sourceUnsigned] = (*convertedArguments)[k];
            NamedVariable& a = arguments[index];
            llvm::Type* to = GetType(targets[k]);
            llvm::Value* value = nullptr;
            if (to->isStructTy())
            {
                uint64_t offset = 0;
                bool inaccessible = false;
                FindCxxBaseOffset(a.TypeAndValue.TypeName, targets[k].TypeName, offset, inaccessible);
                llvm::Value* address = a.Storage != nullptr && a.Storage->getType()->isPointerTy()
                    ? a.Storage : a.Primary->getType()->isPointerTy() ? a.Primary : nullptr;
                if (address == nullptr)
                {
                    auto* spill = AllocaAtEntry(a.Primary->getType(), nullptr, "cxx.byval.slice");
                    builder->CreateStore(a.Primary, spill);
                    address = spill;
                }
                llvm::Value* base = builder->CreateConstInBoundsGEP1_64(
                    builder->getInt8Ty(), address, offset, "cxx.byval.base");
                value = builder->CreateLoad(to, base, "cxx.byval.slice.value");
            }
            else
                value = CreateCast(a.Primary, to, !sourceUnsigned, targets[k].IsUnsignedInteger() != -1);
            NamedVariable converted;
            converted.TypeAndValue = targets[k];
            converted.Primary = value;
            converted.BaseType = to;
            converted.IsRvalue = true;
            a = std::move(converted);
        }
        for (DefaultPlan& plan : plans)
        {
            NamedVariable argument;
            argument.TypeAndValue = plan.parameter;
            argument.IsRvalue = true;
            if (plan.constant != nullptr)
                argument.Primary = plan.constant;
            else if (!plan.record)
                argument.Primary = CreateCallOrInvoke(plan.helper->Function->getFunctionType(),
                    plan.helper->Function, {}, !plan.helper->IsNoexcept, "cxx.byval.default");
            else
            {
                const bool classReference = (plan.parameter.IsCxxRef() || plan.parameter.IsRvalueRef)
                    && plan.parameter.Pointer && !plan.parameter.IsCxxRefToPointer;
                TypeAndValue defaultObjectType = plan.parameter;
                defaultObjectType.VariableName.clear();
                defaultObjectType.IsAlias = false;
                defaultObjectType.IsRvalueRef = false;
                defaultObjectType.IsCxxRefToPointer = false;
                defaultObjectType.DropCxxRef();
                if (classReference)
                {
                    defaultObjectType.Pointer = false;
                    defaultObjectType.PointerDepth = 0;
                    defaultObjectType.ElemPointer = false;
                }
                llvm::Type* objectType = GetType(defaultObjectType);
                llvm::AllocaInst* slot = AllocaAtEntry(objectType, nullptr, "cxx.byval.default.object");
                CreateCallOrInvoke(plan.helper->Function->getFunctionType(), plan.helper->Function,
                                   { slot }, !plan.helper->IsNoexcept, "");
                RegisterOwnedStructTemp(slot, defaultObjectType.TypeName);
                argument.Storage = slot;
                argument.Primary = classReference ? static_cast<llvm::Value*>(slot)
                    : builder->CreateLoad(objectType, slot, "cxx.byval.default.value");
                argument.IsCxxPrvalueTemp = true;
            }
            argument.BaseType = argument.Primary->getType();
            arguments.push_back(std::move(argument));
        }
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            NamedVariable& a = arguments[i];
            const bool direct = std::find(byValue.begin(), byValue.end(), i) != byValue.end();
            if (a.RarePtrs.get().CxxEarlyCopyDecision != nullptr)
                a.RarePtrs.get().CxxEarlyCopyDecision->setOperand(0, builder->getInt1(
                    direct || (a.RarePtrs.get().CxxEarlyCopySlot == nullptr && i < bindKinds.size() && bindKinds[i] == 'v')));
            if (direct && a.RarePtrs.get().CxxEarlyCopySlot != nullptr)
            {
                // The early copy is the by-value parameter: an owned prvalue the call elides into.
                llvm::AllocaInst* slot = a.RarePtrs.get().CxxEarlyCopySlot;
                a.Storage = a.RarePtrs.get().CxxEarlyCopyJoin != nullptr ? static_cast<llvm::Value*>(a.RarePtrs.get().CxxEarlyCopyJoin) : slot;
                a.BaseType = slot->getAllocatedType();
                a.Primary = builder->CreateLoad(slot->getAllocatedType(), a.Storage);
                a.IsRvalue = true;
                a.IsCxxPrvalueTemp = true;
                a.TypeAndValue.VariableName.clear();
            }
        }
        clearMarkers();
        registeredName = name;
        return true;
}

/*
 * The operator form of SwitchCxxDirectByValueCall: the infix wrapper bound under registeredName (a
 * free operator through RequestCxxFreeFunction or a template through RequestCxxFunctionTemplate)
 * supplies its linkage name through its External symbol and its request group.
 */
bool LLVMBackend::SwitchCxxOperatorDirectByValueCall(const std::string& functionName,
                                                     std::vector<NamedVariable>& arguments,
                                                     std::string& registeredName, std::string& error)
{
        lastCxxFreeWrapperLinkage_.clear();
        if (auto fit = functionTable.find(registeredName); fit != functionTable.end())
            for (const auto& symbol : fit->second)
                if (symbol.External && lastCxxFreeWrapperLinkage_.empty())
                    lastCxxFreeWrapperLinkage_ = symbol.UniqueName;
        if (lastCxxFreeWrapperLinkage_.empty()) return true;
        if (cxxFreeWrapperGroups_.find(lastCxxFreeWrapperLinkage_) == cxxFreeWrapperGroups_.end())
        {
            std::string cxxBase = functionName;
            for (size_t pos = 0; (pos = cxxBase.find('.', pos)) != std::string::npos; pos += 2)
                cxxBase.replace(pos, 1, "::");
            for (const std::string& key : { functionName, cxxBase })
                if (auto owner = cxxFunctionTemplateOwnerGroup_.find(key);
                    owner != cxxFunctionTemplateOwnerGroup_.end())
                {
                    cxxFreeWrapperGroups_[lastCxxFreeWrapperLinkage_] = { owner->second, {} };
                    break;
                }
        }
        return SwitchCxxDirectByValueCall(functionName, arguments, registeredName, error);
}

// C++ text of a demangled type: template arguments spelled per the C++ rules (i64 -> long long).
// Empty when a leaf has no C++ spelling.
std::string LLVMBackend::CxxSpellTypeSpelling(const TypeSpelling& spelling) const
{
    std::string text;
    if (spelling.args.empty())
    {
        if (!CxxSpellingForCflatType(
                spelling.base + std::string(spelling.pointerDepth, '*'), text))
            return {};
        return text;
    }
    text = spelling.base;
    for (size_t pos = 0; (pos = text.find('.', pos)) != std::string::npos; pos += 2)
        text.replace(pos, 1, "::");
    text += "<";
    for (size_t i = 0; i < spelling.args.size(); ++i)
    {
        std::string arg = CxxSpellTypeSpelling(spelling.args[i]);
        if (arg.empty()) return {};
        text += (i == 0 ? "" : ", ") + arg;
    }
    text += ">";
    for (int i = 0; i < spelling.pointerDepth; ++i) text += " *";
    return text;
}

// C++ text of a template-instance owner key ('tp.TT$i64.In' -> 'tp::TT<long long>.In'); the
// nested leaf after a registered instance is peeled first. Empty when it cannot be spelled.
std::string LLVMBackend::CxxSpellOwnerKey(std::string_view key) const
{
    // A '$'-free leaf is peeled first: a dotted template argument ('ns.X') must stay whole.
    for (size_t dot = key.rfind('.'); dot != std::string_view::npos && dot > 0;
         dot = key.rfind('.', dot - 1))
    {
        const std::string_view tail = key.substr(dot);
        const std::string prefix(key.substr(0, dot));
        if (tail.find('$') != std::string_view::npos || !IsCxxRecord(prefix)) continue;
        if (std::string head = CxxSpellOwnerKey(prefix); !head.empty())
            return head + std::string(tail);
    }
    TypeSpelling spelling;
    if (DemangleType(*this, key, spelling))
        if (std::string text = CxxSpellTypeSpelling(spelling); !text.empty())
            return text;
    return {};
}

bool LLVMBackend::RequestCxxFreeFunctionImpl(const std::string& functionName,
                                             const std::vector<std::string>& explicitArgs,
                                             std::vector<NamedVariable>& arguments,
                                             std::string& registeredName,
                                             std::string& error,
                                             const std::string& infixOperator,
                                             const std::string& infixLhsName,
                                             const std::string& infixRhsName,
                                             bool adlCall,
                                             const std::vector<std::pair<size_t, size_t>>& braceGroups,
                                             const std::string& memberOwnerType,
                                             bool typeDefaultTrailing,
                                             bool& selectedCalleeIsTemplate,
                                             bool& hasNontrivialCxxByValueArgument)
{
        selectedCalleeIsTemplate = false;
        hasNontrivialCxxByValueArgument = false;
        static constexpr std::string_view kArrayReferenceParameterMarker =
            "(&cflat_array_argument_marker)";
        const bool memberCall = !memberOwnerType.empty();
        const char* const freeRequestTag = adlCall ? "FREE_ADL3" : "FREE";
        const std::string memberName = memberCall
            ? functionName.substr(functionName.rfind('.') == std::string::npos
                ? 0 : functionName.rfind('.') + 1)
            : std::string();
        // A template-instance owner ('tp.TT$i64.In.h') is spelled in C++ ('tp::TT<long long>::In::h')
        // for the request source; clang has no 'TT$i64' name. Diagnostics keep the CFlat spelling.
        const std::string cxxFunctionName = [&] {
            const size_t dot = functionName.rfind('.');
            if (dot == std::string::npos || functionName.substr(0, dot).find('$') == std::string::npos)
                return functionName;
            std::string owner = CxxSpellOwnerKey(functionName.substr(0, dot));
            return owner.empty() ? functionName : owner + functionName.substr(dot);
        }();
        const std::string shownFunctionName = [&] {
            const size_t dot = functionName.rfind('.');
            if (dot == std::string::npos || functionName.substr(0, dot).find('$') == std::string::npos)
                return functionName;
            return SpellNestedOwnerKey(*this, functionName.substr(0, dot)) + functionName.substr(dot);
        }();
        lastCxxRequestClangRejected_ = false;
        lastCxxRequestNoViableAtRequest_ = false;
        /*
         * An INFIX request (`p0 << p1`) lets C++ pick among members, free operators and ADL
         * candidates; it registers under its own wrapper name, never the shared operator name.
         * An operand given as a C++ NAME (`std.cout`, `std.endl`) is spelled into the expression
         * itself instead of becoming a parameter.
         */
        const size_t infixNames = (infixLhsName.empty() ? 0 : 1) + (infixRhsName.empty() ? 0 : 1);
        const bool infix = !infixOperator.empty() && arguments.size() + infixNames == 2
            && explicitArgs.empty();
        const bool unaryOperator = !infixOperator.empty() && arguments.size() == 1
            && explicitArgs.empty()
            && functionName.substr(functionName.rfind('.') == std::string::npos
                ? 0 : functionName.rfind('.') + 1) == "operator" + infixOperator
            && (infixOperator == "+" || infixOperator == "-" || infixOperator == "*"
                || infixOperator == "&" || infixOperator == "!" || infixOperator == "~"
                || infixOperator == "++" || infixOperator == "--");
        const size_t infixRhsIndex = infixLhsName.empty() ? 1 : 0;
        error.clear();
        registeredName.clear();
        static const std::string typeDefaultTargetError =
            "'default' needs a known target type here - it takes its value from the destination, "
            "and this position supplies none. Write the type explicitly (e.g. 'T x = default;' "
            "and use 'x'), or cast the destination.";
        auto typeDefaultNoCtorError = [&](const std::string& diagnostic) {
            for (std::string_view marker : {
                     "no matching constructor for initialization of '",
                     "call to implicitly-deleted default constructor of '",
                     "call to deleted constructor of '" })
            {
                const size_t begin = diagnostic.find(marker);
                if (begin == std::string::npos) continue;
                const size_t typeBegin = begin + marker.size();
                const size_t typeEnd = diagnostic.find('\'', typeBegin);
                if (typeEnd == std::string::npos) continue;
                std::string typeName = diagnostic.substr(typeBegin, typeEnd - typeBegin);
                const size_t aka = diagnostic.find("(aka '", typeEnd);
                if (aka != std::string::npos)
                {
                    const size_t akaBegin = aka + 6;
                    const size_t akaEnd = diagnostic.find('\'', akaBegin);
                    if (akaEnd != std::string::npos)
                        typeName = diagnostic.substr(akaBegin, akaEnd - akaBegin);
                }
                for (size_t at; (at = typeName.find("::")) != std::string::npos;)
                    typeName.replace(at, 2, ".");
                return std::format("the C++ class '{}' has no default constructor, so cflat cannot call it",
                                   typeName);
            }
            return typeDefaultTargetError;
        };
        std::string typeDefaultArgument;
        std::string typeDefaultProbeSource;
        static size_t typeDefaultProbeCounter = 0;
        if (typeDefaultTrailing)
        {
            const size_t callArity = arguments.size() + 1;
            if (memberCall || adlCall || cxxFunctionMacros_.count(functionName) != 0
                || !explicitArgs.empty()
                || HasArityViableCxxFunctionTemplate(functionName, {}, callArity))
            {
                error = typeDefaultTargetError;
                return false;
            }
            const std::string functionPointer = "__cflat_unbound_default_function";
            const std::string functionTarget = CxxNameFromCflat(cxxFunctionName);
            const std::string functionAddress = functionTarget.starts_with("::")
                ? "&" + functionTarget : "&::" + functionTarget;
            std::string pickTemplate = "template<class R";
            std::string pickParameters;
            for (size_t i = 0; i < callArity; ++i)
            {
                const std::string parameter = "A" + std::to_string(i);
                pickTemplate += ", class " + parameter;
                pickParameters += (i == 0 ? "" : ", ") + parameter;
            }
            pickTemplate += "> auto __cflat_unbound_default_pick(R(*) (" + pickParameters
                + ")) -> __cflat_unbound_default_identity<R(*) (" + pickParameters + ")>;\n";
            typeDefaultProbeSource =
                "#include <type_traits>\n"
                "template<class T> struct __cflat_unbound_default_identity { using type = T; };\n"
                + pickTemplate
                + "template<unsigned I, class F> struct __cflat_unbound_default_parameter;\n"
                + "template<unsigned I, class R, class A0, class... A> struct "
                "__cflat_unbound_default_parameter<I, R(*)(A0, A...)> "
                ": __cflat_unbound_default_parameter<I - 1, R(*)(A...)> {};\n"
                + "template<class R, class A0, class... A> struct "
                "__cflat_unbound_default_parameter<0, R(*)(A0, A...)> { using type = A0; };\n"
                + "using __cflat_unbound_default_function = typename decltype("
                "__cflat_unbound_default_pick(" + functionAddress
                + "))::type;\n"
                "using __cflat_unbound_default_parameter_type = typename "
                "__cflat_unbound_default_parameter<" + std::to_string(arguments.size()) + ", "
                + functionPointer + ">::type;\n"
                "using __cflat_unbound_default_value_type = std::remove_cv_t<"
                "std::remove_reference_t<__cflat_unbound_default_parameter_type>>;\n";
            typeDefaultArgument = "__cflat_unbound_default_value_type{}";
        }
        const bool hasDirectConstructionArgument = std::any_of(
            arguments.begin(), arguments.end(), [](const auto& argument) {
                return argument.IsCxxDirectConstruction;
            });
        hasNontrivialCxxByValueArgument = HasNontrivialCxxByValueArgument(functionName, arguments);
        if (!memberCall && !functionName.starts_with("std.") && !adlCall
            && !hasNontrivialCxxByValueArgument)
            if (std::string refusal = GetCxxBindingRefusal(functionName); !refusal.empty())
            {
                auto fit = functionTable.find(functionName);
                if (fit == functionTable.end() || fit->second.empty())
                {
                    error = refusal;
                    return false;
                }
            }
        const bool functionMacro = cxxFunctionMacros_.count(functionName) != 0;
        if ((functionName.find('.') == std::string::npos && !functionMacro && !memberCall && !adlCall)
            || !HasCxxImportGroup())
            return false;
        for (NamedVariable& argument : arguments)
        {
            LowerNonCapturingClosureForCxx(argument);
            if (std::string refusal = CxxClosureArgumentRefusal(argument, functionName);
                !refusal.empty())
            {
                error = std::move(refusal);
                return false;
            }
        }

        auto argumentType = [&](const NamedVariable& arg) {
            TypeAndValue type = CxxFixedArrayDecayType(arg);
            if (IsCxxNullTypedArgument(arg))
            {
                type = TypeAndValue{};
                type.TypeName = "std.nullptr_t";
                return type;
            }
            if (!arg.LiteralIdentity.empty())
                type.TypeName = arg.LiteralIdentity;
            // An int-backed unscoped C++ enum (every MSVC one) arrives with TypeName dropped like a
            // primitive; an IMPORTED enum keeps its identity, a CFlat enum stays its backing.
            else if (type.TypeName.empty() && !type.Pointer && !arg.InferSourceTypeName.empty()
                     && (IsCxxForeignNamespace(arg.InferSourceTypeName)
                         || cxxTypeOwnerGroup_.count(arg.InferSourceTypeName) != 0)
                     && (!ResolveEnumTypeName(arg.InferSourceTypeName).empty()
                         || enumBackingTypes.count(arg.InferSourceTypeName) != 0))
                type.TypeName = arg.InferSourceTypeName;
            // Preserve a floating source type for template deduction even if argument setup
            // widened the LLVM value to match a candidate wrapper.
            else if (arg.InferSourceTypeName == "float" || arg.InferSourceTypeName == "double"
                     || arg.InferSourceTypeName == "longdouble")
                type.TypeName = arg.InferSourceTypeName;
            // An arithmetic result keeps its C++ type (`l + 1` is `long`, not the i64 TypeName).
            if (std::string arith = CxxArithIdentityForArgument(arg, arg.BaseType); !arith.empty())
                type.TypeName = arith;
            // The declared primitive identity outranks the machine-type guess below, which
            // cannot tell `char` from `i8` or `long` from `i64`.
            if (type.TypeName.empty())
                type.TypeName = DeclaredPrimitiveIdentityForCxxArgument(arg, arg.BaseType);
            if (type.TypeName.empty())
            {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
                if (constant != nullptr && IsStringLiteralConstant(constant))
                {
                    type.TypeName = "char";
                    type.Pointer = true;
                }
                else if (arg.BaseType != nullptr && arg.BaseType->isFloatTy())
                    type.TypeName = "float";
                else if (arg.BaseType != nullptr && arg.BaseType->isDoubleTy())
                    type.TypeName = "double";
                else if (arg.BaseType != nullptr && arg.BaseType->isIntegerTy())
                {
                    const unsigned bits = arg.BaseType->getIntegerBitWidth();
                    type.TypeName = bits == 1 ? "bool" : bits <= 8 ? "i8" : bits <= 16 ? "short"
                        : bits <= 32 ? "int" : "i64";
                }
                else if (auto* st = llvm::dyn_cast_or_null<llvm::StructType>(arg.BaseType))
                    type.TypeName = st->getName().str();
                if (type.TypeName.empty()) type.TypeName = arg.InferSourceTypeName;
            }
            if (type.TypeName.empty() && arg.Primary != nullptr)
            {
                if (auto* gep = llvm::dyn_cast<llvm::GEPOperator>(
                        arg.Primary->stripPointerCasts()))
                {
                    type.TypeName = ResolvePointerElementTypeName(gep->getPointerOperand());
                    type.Pointer = !type.TypeName.empty();
                }
            }
            if (type.TypeName.empty() && type.Pointer)
                type.TypeName = arg.InferSourceTypeName;
            return type;
        };
        auto cflatTypeOf = [&](const NamedVariable& arg) {
            TypeAndValue type = argumentType(arg);
            std::string result = type.TypeName;
            for (int i = 0; i < type.ValuePointerDepth(); ++i) result += "*";
            return result;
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

        // A const C++ object argument binds its own wrapper, never the mutable one's name.
        bool constSpelled = false;
        // So does a literal's: its `const char[N]` is in the call, one wrapper per N.
        bool literalArrayArgument = false;
        std::vector<size_t> literalArrayParams;   // wrapper parameters holding such a literal
        /*
         * EVERY fitting overload (templates and non-templates) takes a `T *const &` there: the
         * literal crosses as that pointer without asking clang. A mixed set keeps the literal's
         * array, and RetargetCxxLiteralPointerTemporaries moves a bound temporary to the caller.
         */
        auto literalBindsPointerConstRef = [&](size_t index) {
            bool any = false;
            if (memberCall)
            {
                auto record = cxxRecordEntries_.find(memberOwnerType);
                if (record == cxxRecordEntries_.end() || index == 0) return false;
                const size_t userIndex = index - 1;
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.name != memberName
                        || member.kind != cflat_cinterop::RawCxxMember::Instance
                        || member.paramTypes.size() + 1 != arguments.size()
                        || userIndex >= member.paramTypes.size())
                        continue;
                    if (!IsCxxConstRefToPointerSpelling(member.paramTypes[userIndex])) return false;
                    any = true;
                }
                return any;
            }
            if (auto templates = cxxFunctionTemplates_.find(functionName);
                templates != cxxFunctionTemplates_.end())
                for (const auto& candidate : templates->second)
                {
                    if (candidate.kind != cflat_cinterop::RawFunctionTemplate::Free
                        || arguments.size() < candidate.minArity
                        || arguments.size() > candidate.maxArity
                        || candidate.parameterTypes.empty())
                        continue;
                    const std::string& type = candidate.parameterTypes[
                        std::min(index, candidate.parameterTypes.size() - 1)];
                    if (!IsCxxConstRefToPointerSpelling(type)) return false;
                    any = true;
                }
            if (auto overloads = functionTable.find(functionName); overloads != functionTable.end())
                for (const auto& candidate : overloads->second)
                    if (candidate.IsCxx && !candidate.UniqueName.starts_with("__cflat_")
                        && candidate.Parameters.size() == arguments.size())
                        any = true;
            return any && CxxNonTemplateOverloadsTakePointerConstRef(functionName, {},
                                                                     arguments.size(), index);
        };
        std::vector<std::string> parameterSpellings;
        std::vector<std::string> callArguments;
        std::vector<size_t> functionPointerCallerSlots;
        std::vector<std::pair<size_t, TypeAndValue>> constructionFunctionPointerSlots;
        parameterSpellings.reserve(arguments.size());
        callArguments.reserve(arguments.size());
        // (call argument index, C++ literal spelling) for the literal retry below.
        std::vector<std::pair<size_t, std::string>> literalCallArguments;
        bool hasDeferredMoveLeaf = false;
        // T518: argument `index` must bind a parameter of class `spelling` (by value or reference).
        // fromCopy: the caller made the argument a class prvalue copy (a C++ prvalue, any call form).
        struct DeferredPlaceGuard { size_t index; std::string spelling; std::string cflatType; bool fromCopy = false; };
        std::vector<DeferredPlaceGuard> deferredPlaceGuards;
        size_t currentArgumentIndex = 0;
        auto appendDirectConstruction = [&](NamedVariable& construction,
                                             auto&& self,
                                             std::string& expression) -> bool {
            if (!construction.IsCxxDirectConstruction) return false;
            /*
             * T418: a deferred `?:` argument: the selector is an int, each place leaf the CALLER's
             * object (lvalue), and the wrapper spells the conditional so clang types and elides it.
             */
            /*
             * A captured call (selector, callable, its arguments): the wrapper calls it in the
             * argument position, so a by-value parameter is built in place (guaranteed elision).
             */
            if (construction.RareFields.get().CxxDeferredTernaryShape.starts_with("@F1"))
            {
                const auto& children = construction.RareFields.get().CxxDirectConstructionArguments;
                if (children.size() < 2) return false;
                std::vector<std::string> names;
                for (size_t c = 0; c < children.size(); ++c)
                {
                    const TypeAndValue& type = children[c].TypeAndValue;
                    std::string spelling = "int";
                    names.push_back("p" + std::to_string(parameterSpellings.size()));
                    // An opaque callable (a captured call's own free wrapper) crosses as `void *`.
                    if (c == 1 && children[c].CxxOpaqueCallableSignature != nullptr)
                    {
                        if (!CxxThinFunctionPointerSpelling(*children[c].CxxOpaqueCallableSignature,
                                spelling, false, true))
                            return false;
                        names.back() = "reinterpret_cast<" + spelling + ">(" + names.back() + ")";
                        parameterSpellings.push_back("void *");
                        continue;
                    }
                    if (c == 1 && std::any_of(type.Rare.get().FuncPtrParams.begin(), type.Rare.get().FuncPtrParams.end(),
                            [](const TypeAndValue::FuncPtrParam& p) { return p.FunctionTypeSignature != nullptr; }))
                        return false;
                    if ((c == 1 || type.IsFunctionPointer || IsCxxFunctionDesignatorArgument(children[c]))
                        ? !CxxThinFunctionPointerSpelling(type, spelling, false, c == 1)
                        : c != 0 && !CxxBraceDeferredParameterSpelling(type, spelling))
                        return false;
                    parameterSpellings.push_back(std::move(spelling));
                }
                return SpellCxxCapturedCallShape(construction.RareFields.get().CxxDeferredTernaryShape, names, expression);
            }
            if (!construction.RareFields.get().CxxDeferredTernaryShape.empty())
            {
                std::string defaultSpelling;
                if (!CxxSpellingForCflatType(construction.RareFields.get().CxxDirectConstructionType, defaultSpelling))
                    return false;
                std::vector<std::string> childNames;
                for (size_t c = 0; c < construction.RareFields.get().CxxDirectConstructionArguments.size(); ++c)
                {
                    const NamedVariable& child = construction.RareFields.get().CxxDirectConstructionArguments[c];
                    std::string spelling = "int";
                    if (c != 0 && IsCxxFunctionDesignatorArgument(child))
                    {
                        // T518: a call arm's CFlat function, called only in its selected arm.
                        if (!CxxThinFunctionPointerSpelling(child.TypeAndValue, spelling)) return false;
                    }
                    else if (c != 0)
                    {
                        if (!CxxSpellingForCflatType(child.TypeAndValue.TypeName, spelling)) return false;
                        // A const local stays const: `CV(const CV&)` over `CV(CV&)`, and a distinct wrapper key.
                        spelling = (child.TypeAndValue.IsConstObject() ? "const " : "") + spelling + " &";
                    }
                    childNames.push_back("p" + std::to_string(parameterSpellings.size()));
                    parameterSpellings.push_back(std::move(spelling));
                }
                const std::string& shape = construction.RareFields.get().CxxDeferredTernaryShape;
                expression.clear();
                for (size_t at = 0; at < shape.size(); )
                {
                    if (shape[at] != '@') { expression += shape[at++]; continue; }
                    ++at;
                    if (at < shape.size() && shape[at] == 'S') { expression += childNames.front(); ++at; continue; }
                    if (at < shape.size() && shape[at] == 'D') { expression += defaultSpelling + "()"; ++at; continue; }
                    // T518: the callee is unbound, so clang must prove the parameter is `default`'s class.
                    if (at < shape.size() && shape[at] == 'G')
                    {
                        deferredPlaceGuards.push_back({ currentArgumentIndex, defaultSpelling,
                            construction.RareFields.get().CxxDirectConstructionType });
                        ++at;
                        continue;
                    }
                    const bool callLeaf = at < shape.size() && shape[at] == 'F';
                    if (callLeaf) ++at;
                    const bool movedLeaf = at < shape.size() && shape[at] == 'M';
                    if (movedLeaf) ++at;
                    size_t end = at;
                    while (end < shape.size() && std::isdigit(static_cast<unsigned char>(shape[end]))) ++end;
                    const size_t child = static_cast<size_t>(std::stoul(shape.substr(at, end - at)));
                    if (child >= childNames.size()) return false;
                    if (callLeaf)
                    {
                        if (movedLeaf) return false;
                        expression += childNames[child] + "()";
                        at = end;
                        continue;
                    }
                    if (movedLeaf)
                    {
                        if (construction.RareFields.get().CxxDirectConstructionArguments[child].Storage == nullptr)
                            return false;
                        expression += "std::move(" + childNames[child] + ")";
                        hasDeferredMoveLeaf = true;
                    }
                    else expression += childNames[child];
                    at = end;
                }
                return true;
            }
            // A nested `{a, {b, c}}` element of a brace group has no class of its own: the group's
            // target class builds it, so it is spelled as a list over its children's parameters.
            if (construction.RareFields.get().CxxDirectConstructionType.empty() && construction.CxxDirectConstructionUsesBraces)
            {
                std::string list = "{";
                for (size_t c = 0; c < construction.RareFields.get().CxxDirectConstructionArguments.size(); ++c)
                {
                    NamedVariable& child = construction.RareFields.mut().CxxDirectConstructionArguments[c];
                    const std::string separator = c == 0 ? "" : ", ";
                    if (child.IsCxxDirectConstruction)
                    {
                        std::string nested;
                        if (!self(child, self, nested)) return false;
                        list += separator + nested;
                        continue;
                    }
                    std::string spelling;
                    if (!CxxSpellingForCflatType(argumentType(child).TypeName, spelling)) return false;
                    list += separator + "p" + std::to_string(parameterSpellings.size());
                    parameterSpellings.push_back(std::move(spelling));
                }
                expression = list + "}";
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
            std::vector<std::string> constructorArguments;
            auto hasExactReferenceParameter = [&](size_t index,
                                                   const std::string& spelling,
                                                   bool functionPointer = false,
                                                   bool rvalueReference = false) {
                auto record = cxxRecordEntries_.find(construction.RareFields.get().CxxDirectConstructionType);
                if (record == cxxRecordEntries_.end()) return false;
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                        || member.paramTypes.size()
                            < construction.RareFields.get().CxxDirectConstructionArguments.size() + 1)
                        continue;
                    bool fits = true;
                    for (size_t n = construction.RareFields.get().CxxDirectConstructionArguments.size() + 1;
                         n < member.paramTypes.size(); ++n)
                        if ((n >= member.defaultArgs.size() || member.defaultArgs[n].kind.empty())
                            && !(n + 1 == member.paramTypes.size()
                                && member.paramTypes[n].ends_with("...")))
                        { fits = false; break; }
                    if (!fits || index + 1 >= member.paramTypes.size()) continue;
                    const std::string& parameter = member.paramTypes[index + 1];
                    const bool isRvalueReference = parameter.ends_with("&&");
                    const bool isLvalueReference = parameter.ends_with("&") && !isRvalueReference;
                    const std::string referent = functionPointer
                        ? CxxFunctionPointerReferentParameter(parameter)
                        : (rvalueReference ? isRvalueReference : isLvalueReference)
                            ? StripCxxRefAndCv(parameter) : std::string();
                    if (!referent.empty() && SqueezeCxxSpelling(referent)
                        == SqueezeCxxSpelling(spelling)) return true;
                }
                return false;
            };
            auto hasSelectedExactReferenceParameter = [&](size_t index,
                                                          const std::string& spelling,
                                                          bool functionPointer = false,
                                                          bool rvalueReference = false) {
                auto fallback = [&] {
                    bool selectedReference = false;
                    if (!functionPointer
                        && CxxConstructorThunkParameterIsReference(
                            construction.RareFields.get().CxxDirectConstructionType,
                            construction.RareFields.get().CxxDirectConstructionArguments,
                            index, rvalueReference, selectedReference))
                        return selectedReference;
                    return hasExactReferenceParameter(index, spelling, functionPointer,
                                                      rvalueReference);
                };
                const auto* classInfo = GetCxxClassInfoWithConstructors(
                    construction.RareFields.get().CxxDirectConstructionType);
                auto record = cxxRecordEntries_.find(construction.RareFields.get().CxxDirectConstructionType);
                if (classInfo == nullptr || classInfo->hasCtorTemplate
                    || record == cxxRecordEntries_.end() || !record->second.ctorTemplates.empty())
                    return fallback();
                for (const auto& member : Pin(record->second.members))
                    if (member.kind == cflat_cinterop::RawCxxMember::Constructor
                        && (member.variadic || member.requiresConstructorWrapper))
                        return fallback();
                std::vector<TypeAndValue> argumentTypes;
                std::vector<NamedVariable> argumentVars;
                for (const NamedVariable& argument : construction.RareFields.get().CxxDirectConstructionArguments)
                {
                    TypeAndValue type = argumentType(argument);
                    if (IsCxxFunctionDesignatorArgument(argument))
                        if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(
                                argument.Primary->stripPointerCasts()))
                            if (const FunctionSymbol* symbol = FindSymbolForFunction(fn))
                                type = FuncPtrSigOfSymbol(*symbol);
                    NamedVariable selectedArgument = argument;
                    selectedArgument.TypeAndValue = type;
                    argumentTypes.push_back(type);
                    argumentVars.push_back(std::move(selectedArgument));
                }
                std::string why;
                const auto* selectedCtor = SelectCxxConstructorListed(
                    construction.RareFields.get().CxxDirectConstructionType, argumentTypes, why,
                    /*allowNumericConversions*/ true, &argumentVars, /*allowExplicit*/ true);
                if (selectedCtor == nullptr && !functionPointer)
                {
                    bool selectedReference = false;
                    if (CxxConstructorThunkParameterIsReference(
                            construction.RareFields.get().CxxDirectConstructionType,
                            construction.RareFields.get().CxxDirectConstructionArguments,
                            index, rvalueReference, selectedReference, /*forceClangPick*/ true))
                        return selectedReference;
                    return hasExactReferenceParameter(index, spelling, functionPointer,
                                                      rvalueReference);
                }
                if (selectedCtor == nullptr || index + 1 >= selectedCtor->params.size())
                    return fallback();
                const TypeAndValue& selectedParam = selectedCtor->params[index + 1];
                const bool selectedReference = rvalueReference
                    ? selectedParam.IsRvalueRef
                    : selectedParam.IsAlias || selectedParam.CxxConstRef()
                        || selectedParam.IsRvalueRef;
                if (!selectedReference)
                    return false;
                for (const auto& member : Pin(record->second.members))
                {
                    if (member.kind != cflat_cinterop::RawCxxMember::Constructor
                        || member.linkageName != selectedCtor->linkageName
                        || index + 1 >= member.paramTypes.size())
                        continue;
                    const std::string& parameter = member.paramTypes[index + 1];
                    const bool isRvalueReference = parameter.ends_with("&&");
                    const bool isLvalueReference = parameter.ends_with("&") && !isRvalueReference;
                    const std::string referent = functionPointer
                        ? CxxFunctionPointerReferentParameter(parameter)
                        : (rvalueReference ? isRvalueReference : isLvalueReference)
                            ? StripCxxRefAndCv(parameter) : std::string();
                    return !referent.empty() && SqueezeCxxSpelling(referent)
                        == SqueezeCxxSpelling(spelling);
                }
                return fallback();
            };
            for (size_t ctorArgIndex = 0;
                 ctorArgIndex < construction.RareFields.get().CxxDirectConstructionArguments.size();
                 ++ctorArgIndex)
            {
                NamedVariable& argument =
                    construction.RareFields.mut().CxxDirectConstructionArguments[ctorArgIndex];
                std::string child;
                if (argument.IsCxxDirectConstruction)
                {
                    if (!self(argument, self, child)) return false;
                }
                else
                {
                    if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(argument.Storage);
                        unnamedEnum != nullptr)
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        parameterSpellings.push_back("decltype(" + *unnamedEnum + ")");
                        constructorArguments.push_back(parameter);
                        continue;
                    }
                    if (const std::string unnamedEnumType =
                            CxxUnnamedEnumArgumentTypeSpelling(argument);
                        !unnamedEnumType.empty())
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        std::string spelling = unnamedEnumType;
                        if (!argument.IsRvalue && argument.TypeAndValue.IsConstObject())
                            spelling = "const " + spelling;
                        if (IsProvenCxxScalarLvalue(argument)) spelling += " &";
                        parameterSpellings.push_back(std::move(spelling));
                        constructorArguments.push_back(parameter);
                        continue;
                    }
                    if (IsCxxNullTypedArgument(argument))
                    {
                        parameterSpellings.push_back("std::nullptr_t");
                        constructorArguments.push_back("nullptr");
                        continue;
                    }
                    TypeAndValue childType = argumentType(argument);
                    if (IsCxxFunctionDesignatorArgument(argument))
                        if (auto* fn = llvm::dyn_cast<llvm::Function>(
                                argument.Primary->stripPointerCasts()))
                            if (const FunctionSymbol* symbol = FindSymbolForFunction(fn))
                                childType = FuncPtrSigOfSymbol(*symbol);
                    std::string spelling;
                    if (!argument.RareFields.get().CxxClosureSignature.empty())
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        parameterSpellings.push_back("void *");
                        child = CxxClosureCallArgument(argument, parameter);
                    }
                    else if (CxxThinFunctionPointerSpelling(childType, spelling))
                    {
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        if (IsCxxFunctionDesignatorArgument(argument))
                        {
                            parameterSpellings.push_back(spelling);
                            child = "(*" + parameter + ")";
                        }
                        else if (IsProvenCxxScalarLvalue(argument, true)
                                 && argument.Storage != nullptr)
                        {
                            // Keep a named function pointer an lvalue so clang ranks every ctor
                            // against its source category, including by-value and bool overloads.
                            parameterSpellings.push_back("void *");
                            constructionFunctionPointerSlots.emplace_back(
                                parameterSpellings.size() - 1, childType);
                            argument.Primary = argument.Storage;
                            const std::string cv = CxxConstReceiverKind(argument) != 0
                                ? " const" : "";
                            child = "*static_cast<" + spelling + cv + " *>(" + parameter + ")";
                        }
                        else if (IsCxxRvalueReferenceArgument(argument)
                                 && argument.Storage != nullptr)
                        {
                            // Keep xvalue category and top-level const for clang's overload set.
                            parameterSpellings.push_back("void *");
                            constructionFunctionPointerSlots.emplace_back(
                                parameterSpellings.size() - 1, childType);
                            argument.Primary = argument.Storage;
                            const std::string cv = CxxConstReceiverKind(argument) != 0
                                ? " const" : "";
                            child = "static_cast<" + spelling + cv + " &&>(*static_cast<"
                                + spelling + cv + " *>(" + parameter + "))";
                        }
                        else
                        {
                            // By value: the snapshot the wrapper took is the argument.
                            parameterSpellings.push_back(spelling);
                            child = "static_cast<" + spelling + " &&>(" + parameter + ")";
                        }
                    }
                    else
                    {
                        if (!enumSpelling(childType, spelling)
                            && !CxxSpellingForCflatType(cflatTypeOf(argument), spelling))
                            return false;
                        const bool classValue = !childType.Pointer
                            && IsCxxRecord(childType.TypeName) && !childType.IsInterface;
                        const bool lvalue = classValue ? !IsCxxRvalueReferenceArgument(argument)
                            : IsProvenCxxScalarLvalue(argument);
                        const bool constObject = CxxConstReceiverKind(argument) != 0;
                        std::string parameterSpelling = constObject ? "const " + spelling : spelling;
                        if (classValue) parameterSpelling += lvalue ? " &" : " &&";
                        else if (lvalue && hasSelectedExactReferenceParameter(ctorArgIndex, spelling))
                            parameterSpelling += " &";
                        const std::string parameter = "p"
                            + std::to_string(parameterSpellings.size());
                        parameterSpellings.push_back(std::move(parameterSpelling));
                        child = lvalue ? parameter
                            : "static_cast<" + spelling + " &&>(" + parameter + ")";
                    }
                }
                constructorArguments.push_back(std::move(child));
            }
            if (!error.empty()) return false;
            const char* open = !construction.CxxDirectConstructionUsesBraces ? "("
                : construction.CxxDirectConstructionListInit ? "{" : "({";
            const char* close = !construction.CxxDirectConstructionUsesBraces ? ")"
                : construction.CxxDirectConstructionListInit ? "}" : "})";
            expression = typeSpelling + open;
            for (size_t i = 0; i < constructorArguments.size(); ++i)
                expression += (i == 0 ? "" : ", ") + constructorArguments[i];
            expression += close;
            return true;
        };
        for (size_t i = 0; i < arguments.size(); ++i)
        {
            NamedVariable& arg = arguments[i];
            currentArgumentIndex = i;
            // REFDEF: a sibling-driven copy is a plain class prvalue (clang's conditional result, one
            // ordinary conversion away from any parameter), so no place proof can refuse it.
            if (!arg.RareFields.get().CxxPlaceGuardType.empty() && !arg.CxxCopyBySibling)
            {
                std::string guardSpelling;
                if (!CxxSpellingForCflatType(arg.RareFields.get().CxxPlaceGuardType, guardSpelling))
                    return false;
                deferredPlaceGuards.push_back({ i, guardSpelling, arg.RareFields.get().CxxPlaceGuardType, /*fromCopy*/ true });
            }
            const size_t parameterIndex = parameterSpellings.size();
            TypeAndValue type = argumentType(arg);
            auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
            const bool stringLiteral = constant != nullptr && IsStringLiteralConstant(constant);
            // Only a literal is `const char *`; a char* VALUE stays writable, as C++ sees it
            // (to_chars(first, last, v), format_to_n(out, n, ...) write through it).
            // At `const char *const &` the decayed pointer lives in the caller (as the template path).
            if (stringLiteral && literalBindsPointerConstRef(i))
            {
                parameterSpellings.push_back("const char *const &");
                callArguments.push_back("p" + std::to_string(parameterIndex));
                literalArrayArgument = true;
                continue;
            }
            // A literal is its own `const char[N]` lvalue (see CxxStringLiteralArrayLvalue).
            if (std::string literalArray = stringLiteral
                    ? CxxStringLiteralArrayLvalue(arg, i) : std::string();
                !literalArray.empty())
            {
                literalArrayParams.push_back(parameterIndex);
                parameterSpellings.push_back("const char *");
                callArguments.push_back(std::move(literalArray));
                literalArrayArgument = true;
                if (std::string literal; stringLiteral && CxxStringLiteralSpelling(arg, literal))
                    literalCallArguments.emplace_back(i, std::move(literal));
                continue;
            }
            // A nested braced list of a group is spelled in place (see appendDirectConstruction).
            if (arg.IsCxxDirectConstruction && arg.CxxDirectConstructionUsesBraces
                && arg.RareFields.get().CxxDirectConstructionType.empty())
            {
                std::string listSpelling;
                if (!appendDirectConstruction(arg, appendDirectConstruction, listSpelling))
                {
                    if (error.empty())
                        error = std::format("C++ free function '{}' has a direct class construction "
                                            "argument that cannot be forwarded", functionName);
                    return false;
                }
                callArguments.push_back(std::move(listSpelling));
                continue;
            }
            const std::string cflatType = cflatTypeOf(arg);
            if (type.TypeName.empty())
            {
                error = std::format("C++ free function '{}' has an argument with no C++ type", functionName);
                return false;
            }
            std::string spelling;
            if (!arg.RareFields.get().CxxClosureSignature.empty())
            {
                // A CFlat closure: the wrapper builds the owning __cflat_closure<> prvalue.
                parameterSpellings.push_back("void *");
                arg.RareFields.mut().CxxClosureParam = "p" + std::to_string(parameterIndex);
                callArguments.push_back(CxxClosureCallArgument(arg, arg.RareFields.get().CxxClosureParam));
                continue;
            }
            // The null type needs no header: C++ deduces std::nullptr_t from this spelling.
            if (type.TypeName == "std.nullptr_t" && !type.Pointer)
            {
                parameterSpellings.push_back("decltype(nullptr)");
                callArguments.push_back("p" + std::to_string(parameterIndex));
                continue;
            }
            if (const std::string* unnamedEnum = CxxUnnamedEnumExpression(arg.Storage);
                unnamedEnum != nullptr)
            {
                parameterSpellings.push_back("decltype(" + *unnamedEnum + ")");
                callArguments.push_back("p" + std::to_string(parameterIndex));
                continue;
            }
            const std::string unnamedEnumType = CxxUnnamedEnumArgumentTypeSpelling(arg);
            if (!unnamedEnumType.empty())
            {
                spelling = unnamedEnumType;
                if (!arg.IsRvalue && arg.TypeAndValue.IsConstObject())
                {
                    spelling = "const " + spelling;
                    constSpelled = true;
                }
            }
            if (CxxThinFunctionPointerSpelling(type, spelling))
            {
                if (IsCxxFunctionDesignatorArgument(arg))
                {
                    parameterSpellings.push_back(spelling);
                    callArguments.push_back("(*p" + std::to_string(parameterIndex) + ")");
                }
                else
                {
                    parameterSpellings.push_back("void *");
                    llvm::Type* pointerType = arg.BaseType != nullptr
                        ? arg.BaseType : GetType(arg.TypeAndValue);
                    if (pointerType == nullptr || !pointerType->isPointerTy())
                    {
                        error = std::format("C++ free function '{}' has a function-pointer argument "
                                            "without a pointer type", functionName);
                        return false;
                    }
                    llvm::Value* slot = arg.Storage;
                    if (slot == nullptr)
                    {
                        slot = AllocaAtEntry(pointerType, nullptr, "cxx.fptr.forward");
                        llvm::Value* value = arg.Primary != nullptr ? arg.Primary : LoadArgStorage(arg);
                        builder->CreateStore(value, slot);
                        arg.Storage = slot;
                    }
                    arg.Primary = slot;
                    functionPointerCallerSlots.push_back(parameterIndex);
                    const std::string referent = "*static_cast<" + spelling + " *>(p"
                        + std::to_string(parameterIndex) + ")";
                    // `move f` keeps its caller slot here, so the xvalue is spelled from the move.
                    callArguments.push_back(arg.IsRvalue || arg.IsExplicitMove
                        ? "static_cast<" + spelling + " &&>(" + referent + ")" : referent);
                }
                // A `const T*` callback parameter is invisible to CFlat's signature too.
                constSpelled = constSpelled || spelling.find("const ") != std::string::npos;
                continue;
            }
            if (spelling.empty() && !enumSpelling(type, spelling)
                && !CxxSpellingForCflatType(cflatType, spelling))
            {
                error = std::format("C++ free function '{}' has an argument type that cannot be spelled in C++",
                                    functionName);
                return false;
            }
            if (IsCxxFixedArrayArgument(arg))
            {
                std::vector<uint64_t> dimensions;
                if (arg.TypeAndValue.ConstArraySize != 0)
                {
                    dimensions.push_back(arg.TypeAndValue.ConstArraySize);
                    dimensions.insert(dimensions.end(), arg.TypeAndValue.Rare.get().ConstInnerDimensions.begin(),
                                      arg.TypeAndValue.Rare.get().ConstInnerDimensions.end());
                }
                else
                {
                    llvm::Type* arrayType = arg.BaseType;
                    while (auto* array = llvm::dyn_cast_or_null<llvm::ArrayType>(arrayType))
                    {
                        dimensions.push_back(array->getNumElements());
                        arrayType = array->getElementType();
                    }
                }
                if (dimensions.empty() || !spelling.ends_with("*"))
                {
                    error = std::format("C++ free function '{}' has a fixed-array argument that cannot be spelled",
                                        functionName);
                    return false;
                }
                spelling.pop_back();
                std::string parameter = spelling + " "
                    + std::string(kArrayReferenceParameterMarker);
                for (uint64_t dimension : dimensions)
                    parameter += std::format("[{}]", dimension);
                parameterSpellings.push_back(std::move(parameter));
                callArguments.push_back("p" + std::to_string(parameterIndex));
                continue;
            }
            if (arg.IsCxxDirectConstruction)
            {
                std::string construction;
                if (!appendDirectConstruction(arg, appendDirectConstruction, construction))
                {
                    if (error.empty())
                        error = std::format("C++ free function '{}' has a direct class construction "
                                            "argument that cannot be forwarded", functionName);
                    return false;
                }
                callArguments.push_back(std::move(construction));
                continue;
            }
            // An imported `const T*` (c_str()) keeps its const pointee, as in the template path.
            if (type.PointeeConstBit() && type.Pointer
                && !arg.TypeAndValue.IsFunctionPointer && spelling.ends_with("*")
                && !spelling.starts_with("const "))
            {
                spelling = "const " + spelling;
                // CFlat's signature drops this const: keep the wrapper off the shared name.
                constSpelled = constSpelled || IsCxxRecord(type.TypeName);
            }
            const bool classValue = !type.Pointer && IsCxxRecord(type.TypeName)
                && !type.IsInterface;
            if (classValue)
            {
                if (IsCxxRvalueReferenceArgument(arg))
                {
                    const bool constObject = CxxConstReceiverKind(arg) != 0;
                    constSpelled = constSpelled || constObject;
                    const std::string valueSpelling = constObject && !spelling.starts_with("const ")
                        ? "const " + spelling : spelling;
                    parameterSpellings.push_back(valueSpelling + " &&");
                    std::string xvalue = "static_cast<" + valueSpelling + " &&>(p"
                                         + std::to_string(parameterIndex) + ")";
                    // REFDEF: a `?:` form lets the wrapper's conditional-kind probe see the exact class.
                    if (!arg.RareFields.get().CxxPlaceGuardType.empty() && !arg.CxxCopyBySibling)
                        xvalue = "(true ? " + xvalue + " : " + xvalue + ")";
                    callArguments.push_back(std::move(xvalue));
                }
                else
                {
                    // A const C++ object lvalue binds as one: `std::move` of it is `const T&&`.
                    const bool constObject = !arg.IsRvalue && CxxConstReceiverKind(arg) != 0;
                    constSpelled = constSpelled || constObject;
                    parameterSpellings.push_back((constObject ? "const " : "") + spelling + " &");
                    callArguments.push_back("p" + std::to_string(parameterIndex));
                }
            }
            else
            {
                // VOLCV3: preserve top-level const-only pointer objects as well as const volatile ones.
                if (type.Pointer && (type.CxxTopLevelConst || type.CxxTopLevelVolatile))
                {
                    const bool constObject = type.CxxTopLevelConst
                        && spelling.find("const", spelling.rfind('*')) == std::string::npos;
                    if (constObject) spelling += " const";
                    if (type.CxxTopLevelVolatile) spelling += " volatile";
                    constSpelled = constSpelled || constObject;
                }
                // `stream >> v` writes v: a scalar lvalue operand of an infix `>>` stays one.
                if (infix && infixOperator == ">>" && infixRhsName.empty() && i == infixRhsIndex
                    && !type.Pointer
                    && arg.Storage != nullptr && !arg.IsRvalue)
                    spelling += " &";
                /*
                 * The wrapper hands C++ the argument's own value category, as the class branch
                 * does: a PROVEN lvalue as the CALLER's object (so `std::swap(x, y)` swaps x and y,
                 * not wrapper copies), anything else as an xvalue a non-const `T&` refuses.
                 */
                // RVMOVE: a `move x` brace element is x itself as an xvalue: the wrapper takes `T&&` over x.
                bool movedBraceElement = false;
                for (const auto& [first, count] : braceGroups)
                    movedBraceElement = movedBraceElement || (i >= first && i < first + count);
                // DIRECTBR: so is a moved sibling beside a brace list (the callee's write reaches x).
                if (!braceGroups.empty() && IsCxxMovedScalarBraceObject(arg))
                {
                    parameterSpellings.push_back(spelling + " &&");
                    callArguments.push_back("static_cast<" + spelling + " &&>(p"
                        + std::to_string(parameterIndex) + ")");
                    continue;
                }
                // `move` of a const scalar is `const T&&`: it binds `const T&` and never writes.
                // DERIVBR: a moved sibling beside a brace list too.
                if (!braceGroups.empty() && arg.IsExplicitMove && arg.Storage != nullptr
                    && !type.Pointer && type.IsConstObject() && !IsCxxRecord(type.TypeName)
                    && (type.IsInteger() != -1 || type.IsFloatingPoint() != -1))
                {
                    const std::string constSpelling = "const " + spelling;
                    parameterSpellings.push_back(constSpelling + " &&");
                    callArguments.push_back("static_cast<" + constSpelling + " &&>(p"
                        + std::to_string(parameterIndex) + ")");
                    continue;
                }
                const bool cxxRvalue = !IsProvenCxxScalarLvalue(arg);
                // CREFID: a const scalar lvalue (a brace element of a C++ const object) binds as const.
                // DERIVBR: so does a plain sibling beside a brace list (CONSTBR, the inherited member route).
                if ((movedBraceElement || (!braceGroups.empty() && !arg.IsExplicitMove))
                    && !cxxRvalue && !spelling.ends_with(" &") && !type.Pointer
                    && !spelling.starts_with("const ")
                    && (IsCxxConstScalarSource(arg) || type.IsConstObject()))
                {
                    spelling = "const " + spelling;
                    constSpelled = true;
                }
                if (!cxxRvalue && !spelling.ends_with(" &")) spelling += " &";
                const bool xvalue = cxxRvalue && !spelling.ends_with(" &");
                const std::string parameter = "p" + std::to_string(parameterIndex);
                callArguments.push_back(xvalue
                    ? "static_cast<" + spelling + " &&>(" + parameter + ")" : parameter);
                /*
                 * The temporary lives in the CALLER's frame, as C++'s full-expression temporary
                 * does: a `const T&` result bound to it must not point into the wrapper frame.
                 * The argument says rvalue too, so the call materializes it instead of passing a
                 * source variable's slot (as RequestCxxFunctionTemplate does).
                 */
                if (xvalue)
                {
                    spelling += " &&";
                    arguments[i].IsRvalue = true;
                    // `move p` keeps its object, as in RequestCxxFunctionTemplate.
                    if (!arguments[i].IsExplicitMove || !arguments[i].TypeAndValue.Pointer)
                    {
                        arguments[i].Storage = nullptr;
                        arguments[i].CallerName.clear();
                    }
                }
                parameterSpellings.push_back(std::move(spelling));
            }
        }
        /*
         * A numeric LITERAL list element is written into the list as the literal itself: list
         * initialization accepts a constant that fits (`max<short>({3, 9})`) and refuses one that
         * narrows, which a forwarded parameter cannot express. The parameter stays, unused.
         */
        std::map<size_t, std::string> braceLiteralElements;
        // CNARROW: a constant-valued integer local keeps its caller object in the call, but its
        // value goes in the narrowing probe (clang's list-init sees the constant expression).
        std::map<size_t, std::string> braceProbeConstants;
        for (const auto& [first, count] : braceGroups)
            for (size_t i = first; i < first + count && i < arguments.size(); ++i)
            {
                const NamedVariable& element = arguments[i];
                const std::string& identity = element.LiteralIdentity;
                // An imported enumerator or integer macro is a constant too: its typed constant text
                // goes in the list (clang applies the constant-expression rule to it).
                if (identity.empty() && element.RareFields.get().CxxImportedLiteral.empty())
                {
                    // A folded prvalue (`cl + 1`) carries its constant as the IR value instead.
                    const auto* folded = llvm::dyn_cast_or_null<llvm::ConstantInt>(element.Primary);
                    const std::optional<int64_t> foldedValue = element.ConstFoldInt.has_value()
                        ? element.ConstFoldInt
                        : (element.IsRvalue && folded != nullptr && folded->getBitWidth() <= 64)
                            ? std::optional<int64_t>(folded->getSExtValue()) : std::nullopt;
                    if (foldedValue.has_value() && !element.IsExplicitMove
                        && !element.TypeAndValue.Pointer && element.TypeAndValue.IsInteger() != -1
                        && ResolveEnumTypeName(element.TypeAndValue.TypeName).empty())
                    {
                        const int64_t value = *foldedValue;
                        braceProbeConstants[i] = element.TypeAndValue.IsUnsignedInteger() != -1
                            ? std::to_string(static_cast<uint64_t>(value)) + "ULL"
                            : value == INT64_MIN ? std::string("(-9223372036854775807LL - 1)")
                            : std::to_string(value) + "LL";
                    }
                    continue;
                }
                const std::string forwarded = callArguments[i];
                // Recorded after the literal spelling below replaced the forwarded parameter.
                struct RecordLiteral
                {
                    std::map<size_t, std::string>& literals;
                    const std::vector<std::string>& calls;
                    const std::string& forwarded;
                    size_t index;
                    ~RecordLiteral()
                    {
                        if (calls[index] != forwarded) literals[index] = calls[index];
                    }
                } recordLiteral{ braceLiteralElements, callArguments, forwarded, i };
                if (identity.empty())
                {
                    callArguments[i] = element.RareFields.get().CxxImportedLiteral;
                    continue;
                }
                if (auto* constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(element.Primary))
                {
                    static const std::map<std::string, std::pair<std::string, unsigned>> suffixes = {
                        { "int", { "", 32 } }, { "long", { "L", 64 } }, { "i64", { "LL", 64 } },
                        { "uint", { "U", 32 } }, { "ulong", { "UL", 64 } }, { "u64", { "ULL", 64 } },
                    };
                    auto suffix = suffixes.find(identity);
                    if (suffix == suffixes.end()) continue;
                    const bool isUnsigned = identity.front() == 'u';
                    const llvm::APInt value = isUnsigned
                        ? constant->getValue().zextOrTrunc(suffix->second.second)
                        : constant->getValue().sextOrTrunc(suffix->second.second);
                    if (!isUnsigned && value.isMinSignedValue())
                        callArguments[i] = "(" + llvm::toString(value + 1, 10, true)
                            + suffix->second.first + " - 1)";
                    else
                        callArguments[i] = llvm::toString(value, 10, !isUnsigned)
                            + suffix->second.first;
                }
                else if (auto* real = llvm::dyn_cast_or_null<llvm::ConstantFP>(element.Primary);
                         real != nullptr && real->getValueAPF().isFinite()
                             && (identity == "double" || identity == "float"))
                {
                    llvm::APFloat value = real->getValueAPF();
                    bool lossy = false;
                    value.convert(llvm::APFloat::IEEEdouble(), llvm::APFloat::rmNearestTiesToEven,
                                  &lossy);
                    callArguments[i] = std::format("{:a}", value.convertToDouble())
                        + (identity == "float" ? "f" : "");
                    if (!callArguments[i].starts_with("-")) callArguments[i] = "0x" + callArguments[i];
                    else callArguments[i] = "-0x" + callArguments[i].substr(1);
                }
            }

        std::vector<std::string> cxxExplicitArgs;
        cxxExplicitArgs.reserve(explicitArgs.size());
        for (const std::string& typeArg : explicitArgs)
        {
            if (typeArg.starts_with("#"))
            {
                cxxExplicitArgs.push_back(typeArg.substr(1));
                continue;
            }
            std::string spelling;
            if (!CxxSpellingForCflatType(typeArg, spelling))
            {
                error = std::format("C++ free function '{}' has an explicit type argument that cannot be spelled in C++",
                                    functionName);
                return false;
            }
            cxxExplicitArgs.push_back(std::move(spelling));
        }

        // Each brace group (first expanded argument, element count) is written back as one list,
        // or, for a caller-backed wrapper, as the std::initializer_list over the caller's array.
        const std::vector<std::string>* backedLists = nullptr;
        auto groupBraceCalls = [&](const std::vector<std::string>& calls) {
            if (braceGroups.empty()) return calls;
            std::vector<std::string> grouped;
            size_t i = 0;
            size_t g = 0;
            for (const auto& [first, count] : braceGroups)  // ascending, in argument order
            {
                while (i < first && i < calls.size()) grouped.push_back(calls[i++]);
                std::string list = "{";
                for (size_t k = 0; k < count && i < calls.size(); ++k, ++i)
                    list += (k == 0 ? "" : ", ") + calls[i];
                grouped.push_back(backedLists != nullptr && g < backedLists->size()
                                      ? (*backedLists)[g] : list + "}");
                ++g;
            }
            while (i < calls.size()) grouped.push_back(calls[i++]);
            return grouped;
        };
        auto makeTarget = [&](const std::vector<std::string>& ungroupedCalls) {
            std::vector<std::string> calls = groupBraceCalls(ungroupedCalls);
            if (typeDefaultTrailing) calls.push_back(typeDefaultArgument);
            if (memberCall)
            {
                std::string target = calls.empty() ? std::string("p0") : calls.front();
                target = arguments.front().TypeAndValue.Pointer
                    ? target + "->" + memberName
                    : "(" + target + ")." + memberName;
                target += "(";
                for (size_t i = 1; i < calls.size(); ++i)
                    target += (i == 1 ? "" : ", ") + calls[i];
                return target + ")";
            }
            // An ADL call is written unqualified so C++ searches the arguments' associated
            // namespaces and hidden friends, as a range-for's free begin/end lookup does.
            std::string target = adlCall ? functionName.substr(functionName.rfind('.') + 1)
                : functionMacro ? functionName   // `::assert(...)` would not expand the macro
                                : CxxNameFromCflat(cxxFunctionName);
            if (infix)
                target = (infixLhsName.empty() ? calls[0] : CxxNameFromCflat(infixLhsName))
                    + " " + infixOperator + " "
                    + (infixRhsName.empty() ? calls[infixRhsIndex]
                                            : CxxNameFromCflat(infixRhsName));
            else if (unaryOperator)
                target = infixOperator + calls[0];
            if (infix || unaryOperator) {}
            else if (!cxxExplicitArgs.empty())
            {
                // `operator<<int>` lexes as `operator<<`: a name ending in '<' needs a space.
                if (!target.empty() && target.back() == '<') target += ' ';
                target += "<";
                for (size_t i = 0; i < cxxExplicitArgs.size(); ++i)
                {
                    if (i != 0) target += ", ";
                    target += cxxExplicitArgs[i];
                }
                target += ">";
            }
            if (!infix && !unaryOperator)
            {
                target += "(";
                for (size_t i = 0; i < calls.size(); ++i)
                {
                    if (i != 0) target += ", ";
                    target += calls[i];
                }
                target += ")";
            }
            return target;
        };

        // operandOwnerGroups: the direct owners, tried first as an infix request's primary.
        // dependencyGroups adds what those owners' requests compiled against (template arguments).
        std::vector<size_t> operandOwnerGroups;
        std::vector<size_t> dependencyGroups;
        std::unordered_set<std::string> visitedDependencyTypes;
        auto collectTypeDependencies = [&](const std::string& type) {
            std::string base = type;
            while (!base.empty() && base.back() == '*') base.pop_back();
            if (auto owner = cxxTypeOwnerGroup_.find(base);
                owner != cxxTypeOwnerGroup_.end()
                && owner->second < cxxImportGroups_.size()
                && !cxxImportGroups_[owner->second].headers.empty()
                && std::find(operandOwnerGroups.begin(), operandOwnerGroups.end(), owner->second)
                       == operandOwnerGroups.end())
                operandOwnerGroups.push_back(owner->second);
            CollectCxxTypeOwnerGroups(base, dependencyGroups, visitedDependencyTypes);
        };
        auto collectConstructionDependencies = [&](auto&& self,
                                                    const NamedVariable& construction) -> void {
            if (!construction.IsCxxDirectConstruction) return;
            collectTypeDependencies(construction.RareFields.get().CxxDirectConstructionType);
            for (const NamedVariable& child : construction.RareFields.get().CxxDirectConstructionArguments)
            {
                collectTypeDependencies(cflatTypeOf(child));
                self(self, child);
            }
        };
        for (const auto& argument : arguments)
        {
            collectTypeDependencies(cflatTypeOf(argument));
            for (const std::string& type : FunctionValueSignatureTypes(argument)) collectTypeDependencies(type);
            collectConstructionDependencies(collectConstructionDependencies, argument);
        }
        for (const std::string& explicitArg : explicitArgs)
            if (!explicitArg.starts_with("#")) collectTypeDependencies(explicitArg);

        // T518: the place guard re-forms a plain free call only; other call forms refuse.
        // REFDEF: a caller-made copy is an ordinary prvalue in every call form, so it is exempt.
        std::string placeGuardError;
        const bool nonPlainCallForm = memberCall || infix || unaryOperator || adlCall
            || !braceGroups.empty() || !explicitArgs.empty();
        const bool shapeGuard = std::any_of(deferredPlaceGuards.begin(), deferredPlaceGuards.end(),
            [](const DeferredPlaceGuard& guard) { return !guard.fromCopy; });
        if (shapeGuard && nonPlainCallForm)
        {
            error = std::format("a '?:' argument of C++ '{}' cannot be checked against its parameter "
                                "type in this call form", functionName);
            return false;
        }
        const std::string cxxBase = [&] {
            if (memberCall)
                return CxxNameFromCflat(memberOwnerType) + "::" + memberName;
            std::string result = cxxFunctionName;
            for (size_t pos = 0; (pos = result.find('.', pos)) != std::string::npos; pos += 2)
                result.replace(pos, 1, "::");
            return result;
        }();
        auto namedParameter = [&](std::string spelling, const std::string& name) {
            const size_t marker = spelling.find(kArrayReferenceParameterMarker);
            if (marker != std::string::npos)
            {
                spelling.replace(marker, kArrayReferenceParameterMarker.size(),
                                 "(&" + name + ")");
                return spelling;
            }
            return spelling + " " + name;
        };
        struct FreeWrapper
        {
            std::string name;
            std::string bindName;
            std::string source;
            std::vector<std::string> calls;
        };
        auto makeWrapper = [&](const std::vector<std::string>& calls, bool literal, bool braceDefault = false) {
            const std::string savedTypeDefaultArgument = typeDefaultArgument;
            const std::string typeDefaultSuffix = typeDefaultTrailing
                ? "_" + std::to_string(++typeDefaultProbeCounter) : std::string();
            // Brace retry passes `{}` as C++ would; proxy gates (plain + braced) keep a set the default's type
            // alone would decide ambiguous, and a template cannot win the braced gate.
            std::string braceGate;
            if (braceDefault)
            {
                const std::string proxy = "__cflat_unbound_default_any" + typeDefaultSuffix + "{}";
                typeDefaultArgument = proxy;
                braceGate = " using __cflat_unbound_default_gate" + typeDefaultSuffix + " = decltype("
                    + makeTarget(calls) + ");";
                typeDefaultArgument = "{" + proxy + "}";
                braceGate += " using __cflat_unbound_default_list_gate" + typeDefaultSuffix + " = decltype("
                    + makeTarget(calls) + ");";
                typeDefaultArgument = "{}";
            }
            else if (typeDefaultTrailing)
                typeDefaultArgument = "__cflat_unbound_default_value_type" + typeDefaultSuffix + "{}";
            const std::string target = makeTarget(calls);
            std::string guardKey;
            for (const DeferredPlaceGuard& guard : deferredPlaceGuards)
                guardKey += std::format("|place{}{}", guard.index, guard.spelling);
            if (adlCall && !cxxAdlVisibleStandIns_.empty()) guardKey += "|visible" + cxxAdlVisibleStandIns_;
            const uint64_t hash = HashWrapperKey(functionName + target + guardKey
                                                 + std::format("|{}", parameterSpellings.size())
                                                 + (braceGroups.empty() ? "" : "|list-probe")
                                                 + [&] {
                                                       std::string result;
                                                       for (const auto& p : parameterSpellings) result += "|" + p;
                                                       for (const auto& a : cxxExplicitArgs) result += "|" + a;
                                                       return result;
            }());
            FreeWrapper wrapper;
            wrapper.calls = calls;
            wrapper.name = std::format("__cflat_free_{:016x}", hash);
            if (IsCHeaderFunctionMacro(functionName) || IsImportedCxxFunctionMacro(functionName))
                cxxMacroCallWrappers_.insert(wrapper.name);
            // Literal, infix, explicit and closure-argument wrappers register under their unique name (two
            // closure classes look alike to CFlat). So does `std.errc()`: the enum name stays a type.
            wrapper.bindName = (infix || unaryOperator || adlCall || !explicitArgs.empty() || literal
                                || constSpelled || literalArrayArgument
                                || !functionPointerCallerSlots.empty()
                                || !ResolveEnumTypeName(functionName).empty()
                                || !braceGroups.empty() || hasDirectConstructionArgument
                                || !CxxClosureResultSources(arguments).empty())
                ? wrapper.name : functionName;
            std::string parameters;
            for (size_t i = 0; i < parameterSpellings.size(); ++i)
            {
                if (i != 0) parameters += ", ";
                parameters += namedParameter(parameterSpellings[i], "p" + std::to_string(i));
            }
            std::string call = target;
            if (adlCall)
            {
                /*
                 * ADL ONLY ([stmt.ranged]): the call is made inside a namespace whose deleted
                 * zero-argument overload ends ordinary unqualified lookup there, so a global or
                 * non-associated function of that name is never a candidate.
                 */
                const std::string scope = wrapper.name + "_adl";
                std::string forward;
                // Each parameter is forwarded as its declared type: an rvalue-reference one binds a literal.
                for (size_t i = 0; i < parameterSpellings.size(); ++i)
                {
                    const std::string pi = "p" + std::to_string(i);
                    forward += (i != 0 ? ", " : "") + std::string("static_cast<decltype(") + pi
                        + ") &&>(" + pi + ")";
                }
                // An unqualified name is an ordinary call plus ADL: the global overloads stay visible.
                const std::string hideGlobal = functionName.find('.') == std::string::npos
                    ? std::string() : "void " + target.substr(0, target.find('(')) + "() = delete; ";
                /*
                 * CALLRES: deleted stand-ins for the call's visible CFlat overloads. The using-directive
                 * puts them in global-scope lookup beside ADL's set, so one of them winning fails the call.
                 */
                std::string visible;
                if (!cxxAdlVisibleStandIns_.empty() && hideGlobal.empty())
                {
                    wrapper.source = "namespace " + scope + "_visible { " + cxxAdlVisibleStandIns_ + " }\n";
                    visible = "using namespace ::" + scope + "_visible; ";
                }
                wrapper.source += "namespace " + scope + " { " + visible + hideGlobal
                    + "inline decltype(auto) call(" + parameters + ") noexcept(noexcept("
                    + target + ")) { return " + target + "; } }\n";
                call = scope + "::call(" + forward + ")";
            }
            /*
             * List narrowing is a warning-as-error that the wrappers' -Wno-everything silences, but
             * in a SFINAE context it is a substitution failure. A declaration-only probe template
             * re-forms the call with every element dependent (literals through a dependent comma)
             * and the wrapper names it after its return, so a narrowing list does not compile.
             */
            std::string narrowingCheck;
            if (!braceGroups.empty())
            {
                std::vector<std::string> probeCalls = calls;
                for (const auto& [index, literalSpelling] : braceLiteralElements)
                    if (index < probeCalls.size())
                        probeCalls[index] = "(void(Z()), " + literalSpelling + ")";
                for (const auto& [index, constantSpelling] : braceProbeConstants)
                    if (index < probeCalls.size() && braceLiteralElements.count(index) == 0)
                        probeCalls[index] = "(void(Z()), " + constantSpelling + ")";
                const std::string probe = wrapper.name + "_list_narrowing";
                std::string probeParameters = "Z";
                std::string probeArguments = "0";
                std::string templateParameters = "class Z";
                for (size_t i = 0; i < parameterSpellings.size(); ++i)
                {
                    const std::string index = std::to_string(i);
                    templateParameters += ", class A" + index;
                    probeParameters += ", A" + index + " && p" + index;
                    probeArguments += ", static_cast<decltype(p" + index + ") &&>(p" + index + ")";
                }
                wrapper.source += "template <" + templateParameters + "> auto " + probe + "("
                    + probeParameters + ") -> decltype(" + makeTarget(probeCalls) + ");\n";
                narrowingCheck = " using " + probe + "_t = decltype(" + probe + "(" + probeArguments
                    + "));";
            }
            /*
             * T518: an unbound callee's parameter is only known here. The probe re-forms the call with
             * the `?:` replaced by a proxy whose only conversion yields a P prvalue: the overload clang
             * selects (templates and default arguments included) must take P there - by value or by a
             * reference a prvalue binds. A parameter of another class would need a second user-defined
             * conversion, so the probe, and the wrapper with it, does not compile.
             */
            std::string placeCheck;
            for (const DeferredPlaceGuard& guard : deferredPlaceGuards)
            {
                if (guard.index >= calls.size()) continue;
                const std::string probe = wrapper.name + "_place" + std::to_string(guard.index);
                std::vector<std::string> probeCalls = calls;
                probeCalls[guard.index] = "Z()";
                std::string templateParameters = "class Z";
                std::string probeParameters = "Z";
                std::string probeArguments = probe + "_proxy()";
                for (size_t i = 0; i < parameterSpellings.size(); ++i)
                {
                    const std::string index = std::to_string(i);
                    templateParameters += ", class A" + index;
                    probeParameters += ", A" + index + " && p" + index;
                    probeArguments += ", static_cast<decltype(p" + index + ") &&>(p" + index + ")";
                }
                wrapper.source += "struct " + probe + "_proxy { operator " + guard.spelling + "() const; };\n";
                wrapper.source += "template <" + templateParameters + "> auto " + probe + "("
                    + probeParameters + ") -> decltype(" + makeTarget(probeCalls) + ");\n";
                placeCheck += " using " + probe + "_t = decltype(" + probe + "(" + probeArguments + "));";
            }
            wrapper.source += "extern \"C\" __attribute__((weak)) decltype(auto) " + wrapper.name + "("
                + parameters + ") noexcept(noexcept(" + call + ")) { return " + call + ";"
                + narrowingCheck + placeCheck + braceGate + " }\n";
            if (hasDeferredMoveLeaf) wrapper.source.insert(0, "#include <utility>\n");
            if (braceDefault)
            {
                wrapper.source.insert(0, "struct __cflat_unbound_default_any" + typeDefaultSuffix
                    + " { template<class T> operator T() const; };\n");
                typeDefaultArgument = savedTypeDefaultArgument;
            }
            else if (typeDefaultTrailing)
            {
                std::string probeSource = typeDefaultProbeSource;
                for (std::string_view name : {
                         "__cflat_unbound_default_value_type",
                         "__cflat_unbound_default_parameter_type",
                         "__cflat_unbound_default_function",
                         "__cflat_unbound_default_identity",
                         "__cflat_unbound_default_pick",
                         "__cflat_unbound_default_parameter" })
                {
                    size_t at = 0;
                    while ((at = probeSource.find(name, at)) != std::string::npos)
                    {
                        const size_t end = at + name.size();
                        if (end < probeSource.size()
                            && ((probeSource[end] >= 'a' && probeSource[end] <= 'z')
                                || (probeSource[end] >= 'A' && probeSource[end] <= 'Z')
                                || (probeSource[end] >= '0' && probeSource[end] <= '9')
                                || probeSource[end] == '_'))
                        {
                            at = end;
                            continue;
                        }
                        probeSource.insert(at + name.size(), typeDefaultSuffix);
                        at += name.size() + typeDefaultSuffix.size();
                    }
                }
                wrapper.source.insert(0, probeSource);
                typeDefaultArgument = savedTypeDefaultArgument;
            }
            return wrapper;
        };
        /*
         * Re-binds a brace-list call whose first wrapper's result can carry an address over
         * CALLER-frame list storage (C++ keeps the list to the end of the full-expression). The
         * second wrapper takes one `E *` per list after the forwarded parameters, constructs the
         * elements there, and passes an initializer_list over them; the caller allocates each
         * `E[N]` and destroys its elements as statement temporaries. 1 bound, 0 not applicable
         * (the caller refuses), -1 clang refused the second wrapper (backedError says why).
         */
        auto bindBraceBacked = [&](const CxxRequestGroup& group, const CSigEntry& first,
                                   const FreeWrapper& firstWrapper, std::string& backedError,
                                   bool onlyNontrivial) -> int {
            // Each list must reach the callee directly as its std::initializer_list argument (an
            // aggregate, array, or converted container temporary would still die in the wrapper).
            std::vector<std::string> elements;
            size_t grouped = 0;
            for (const auto& [firstIndex, count] : braceGroups)
            {
                const size_t argument = firstIndex - grouped;
                grouped += count - 1;
                if (argument >= first.braceListElementSpellings.size()
                    || first.braceListElementSpellings[argument].empty())
                    return 0;
                elements.push_back(first.braceListElementSpellings[argument]);
            }
            if (infix || unaryOperator || adlCall || builder == nullptr || builder->GetInsertBlock() == nullptr)
                return 0;
            std::vector<TypeAndValue> elementTypes(elements.size());
            std::vector<llvm::Type*> elementTys(elements.size(), nullptr);
            for (size_t g = 0; g < elements.size(); ++g)
            {
                if (!MapCTypeToTypeAndValue(elements[g], elementTypes[g], true)) return 0;
                elementTys[g] = GetType(elementTypes[g]);
                if (elementTys[g] == nullptr || !elementTys[g]->isSized()) return 0;
            }
            if (onlyNontrivial
                && std::none_of(elementTypes.begin(), elementTypes.end(), [&](const TypeAndValue& e) {
                       return !e.Pointer && IsForeignNontrivialCxxClass(e.TypeName);
                   }))
                return 0;
            const std::string name = firstWrapper.name + "_backed";
            std::string typedefs = "#include <initializer_list>\n#include <new>\n";
            std::string parameters;
            for (size_t i = 0; i < parameterSpellings.size(); ++i)
                parameters += (i != 0 ? ", " : "")
                    + namedParameter(parameterSpellings[i], "p" + std::to_string(i));
            std::string body;
            std::vector<std::string> lists;
            for (size_t g = 0; g < braceGroups.size(); ++g)
            {
                const auto& [firstIndex, count] = braceGroups[g];
                const std::string element = name + "_e" + std::to_string(g);
                const std::string storage = "s" + std::to_string(g);
                const std::string il = "__cflat_list_" + std::to_string(g);
                const std::string listType = "std::initializer_list<" + element + ">";
                typedefs += "typedef " + elements[g] + " " + element + ";\n";
                parameters += (parameters.empty() ? "" : ", ") + element + " * " + storage;
                for (size_t k = 0; k < count && firstIndex + k < firstWrapper.calls.size(); ++k)
                    body += "::new ((void*)(" + storage + " + " + std::to_string(k) + ")) "
                        + element + "(" + firstWrapper.calls[firstIndex + k] + "); ";
                body += CxxInitializerListOverStorage(listType, il, storage, count);
                lists.push_back(listType + "(" + il + ")");
            }
            backedLists = &lists;
            const std::string target = makeTarget(firstWrapper.calls);
            backedLists = nullptr;
            const std::string source = typedefs + "extern \"C\" __attribute__((weak)) decltype(auto) "
                + name + "(" + parameters + ") noexcept(noexcept(" + makeTarget(firstWrapper.calls)
                + ")) { " + body + " return " + target + "; }\n";
            CSigEntry backed;
            if (!RequestGeneratedCxxWrapper(group, source, name, freeRequestTag, backed, backedError))
            {
                backedError = FirstCxxErrorLine(backedError);
                return -1;
            }
            const size_t storageBase = parameterSpellings.size();
            if (backed.params.size() != storageBase + braceGroups.size())
            {
                backedError = "the caller-backed wrapper has an unexpected signature";
                return -1;
            }
            auto known = [&] {
                if (auto fit = functionTable.find(name); fit != functionTable.end())
                    for (const auto& symbol : fit->second)
                        if (symbol.External && symbol.UniqueName == name) return true;
                return false;
            };
            if (!known())
            {
                backed.name = name;
                RegisterCSignatures({ backed }, group.headers.front());
                if (!known())
                {
                    backedError = "the caller-backed wrapper could not be registered";
                    return -1;
                }
            }
            for (size_t g = 0; g < braceGroups.size(); ++g)
            {
                const size_t count = braceGroups[g].second;
                const uint64_t align = std::max<uint64_t>(
                    GetEffectiveAlignmentForType(elementTypes[g].TypeName, elementTys[g]),
                    module->getDataLayout().getABITypeAlign(elementTys[g]).value());
                auto* arrayTy = llvm::ArrayType::get(elementTys[g], count);
                auto* array = AllocaAtEntry(arrayTy, nullptr, "cxx.brace.list", align);
                if (!elementTypes[g].Pointer && IsForeignNontrivialCxxClass(elementTypes[g].TypeName))
                    RegisterOwnedBraceListTemp(array, elementTypes[g].TypeName, count);
                auto* dataPtr = builder->CreateInBoundsGEP(
                    arrayTy, array, { builder->getInt64(0), builder->getInt64(0) },
                    "cxx.brace.list.data");
                NamedVariable data;
                data.TypeAndValue = backed.params[storageBase + g];
                data.TypeAndValue.VariableName.clear();
                data.Primary = dataPtr;
                data.BaseType = dataPtr->getType();
                data.Storage = nullptr;
                data.IsRvalue = true;
                arguments.push_back(std::move(data));
            }
            registeredName = name;
            return 1;
        };
        /*
         * A string literal is forwarded as `const char *` first; only when clang refuses that
         * does a second wrapper spell the literal itself (see RequestCxxFunctionTemplate).
         */
        std::vector<FreeWrapper> wrappers{ makeWrapper(callArguments, false) };
        if (!literalCallArguments.empty())
        {
            std::vector<std::string> literalCalls = callArguments;
            for (const auto& [index, spelling] : literalCallArguments) literalCalls[index] = spelling;
            wrappers.push_back(makeWrapper(literalCalls, true));
        }
        // Deduction from the address misses a candidate widened by trailing C++ defaults or beside a template.
        if (typeDefaultTrailing && deferredPlaceGuards.empty() && literalCallArguments.empty())
            wrappers.push_back(makeWrapper(callArguments, false, true));
        for (const FreeWrapper& wrapper : wrappers)
            if (auto fit = functionTable.find(wrapper.bindName); fit != functionTable.end())
                for (const auto& symbol : fit->second)
                    if (symbol.External && symbol.UniqueName == wrapper.name)
                    {
                        registeredName = wrapper.bindName;
                        lastCxxFreeWrapperLinkage_ = wrapper.name;
                        return true;
                    }

        std::string lastError;
        int lastErrorScopeScore = -1;
        /*
         * Rank a rejected probe by the deepest path segment clang names as missing (or, for a
         * non-leaf, as not a scope): a group that resolved the scope outranks every scope miss,
         * and one that found the leaf outranks a leaf miss. Ties: first-segment ownership.
         */
        auto cxxProbeScopeScore = [&](size_t primary, const std::string& probeError) {
            std::vector<std::string> path;
            for (size_t start = 0;;)
            {
                const size_t sep = cxxBase.find("::", start);
                path.push_back(cxxBase.substr(start, sep == std::string::npos
                    ? std::string::npos : sep - start));
                if (sep == std::string::npos) break;
                start = sep + 2;
            }
            const bool ownsLead = primary < cxxImportGroups_.size()
                && cxxImportGroups_[primary].namespaces.count(path.front()) != 0;
            const std::string diagnostic = FirstCxxErrorLine(probeError);
            int missDepth = -1;
            std::string qualifiedScope;
            for (size_t i = 0; i < path.size(); ++i)
            {
                const std::string& segment = path[i];
                const bool namesScope = i == 0
                    ? diagnostic.find("in the global namespace") != std::string::npos
                        || diagnostic.find(" in ") == std::string::npos
                    : diagnostic.find("in namespace '" + qualifiedScope + "'") != std::string::npos
                        || diagnostic.find("in '" + qualifiedScope + "'") != std::string::npos;
                if ((diagnostic.find("no member named '" + segment + "'") != std::string::npos
                        && namesScope)
                    || (i + 1 < path.size() && diagnostic.find("'" + segment
                            + "' is not a class, namespace, or enumeration") != std::string::npos)
                    || (i == 0 && diagnostic.find("use of undeclared identifier '" + segment + "'")
                        != std::string::npos))
                    missDepth = static_cast<int>(i);
                if (!qualifiedScope.empty()) qualifiedScope += "::";
                qualifiedScope += segment;
            }
            if (missDepth >= 0) return missDepth * 2 + (ownsLead ? 1 : 0);
            return static_cast<int>(path.size()) * 2 + (ownsLead ? 1 : 0);
        };
        auto shouldReplaceCxxProbeError = [&](int score, size_t attempt,
                                               const std::string& probeError) {
            return score > lastErrorScopeScore
                || (score == lastErrorScopeScore
                    && (attempt == 0 || (lastError.find("consteval") != std::string::npos
                        && probeError.find("unavailable") != std::string::npos)));
        };
        std::vector<size_t> candidateGroups;
        // An infix request is keyed on its operands, not on the operator's name: try the groups
        // that own the operand types first, then every group declaring the namespace. The
        // per-name owner memo is neither read nor written - one pair must not steer another.
        if (infix || unaryOperator || adlCall)
        {
            candidateGroups = operandOwnerGroups;
            const std::string lead = unaryOperator && !arguments.empty()
                ? arguments[0].TypeAndValue.TypeName
                : !infixLhsName.empty() ? infixLhsName
                : !infixRhsName.empty() ? infixRhsName : functionName;
            for (size_t group : CandidateCxxGroupsFor(CxxNameFromCflat(lead) + "::"))
                if (std::find(candidateGroups.begin(), candidateGroups.end(), group)
                    == candidateGroups.end())
                    candidateGroups.push_back(group);
        }
        else if (memberCall)
        {
            if (auto owner = cxxTypeOwnerGroup_.find(memberOwnerType);
                owner != cxxTypeOwnerGroup_.end() && owner->second < cxxImportGroups_.size())
                candidateGroups.push_back(owner->second);
            else
                candidateGroups = CandidateCxxGroupsFor(cxxBase);
        }
        else if (auto owner = cxxFunctionOwnerGroup_.find(functionName);
            owner != cxxFunctionOwnerGroup_.end() && owner->second < cxxImportGroups_.size())
            candidateGroups.push_back(owner->second);
        else if (auto owner = cxxFunctionTemplateOwnerGroup_.find(functionName);
                 owner != cxxFunctionTemplateOwnerGroup_.end()
                     && owner->second < cxxImportGroups_.size())
            candidateGroups.push_back(owner->second);
        else
            candidateGroups = CandidateCxxGroupsFor(cxxBase);
        for (size_t primary : candidateGroups)
        {
            CxxRequestGroup group = MakeCxxRequestGroup(primary, dependencyGroups);
            if (group.headers.empty()) continue;
            CxxRequestGroupScope groupScope(*this, &group);
            for (size_t attempt = 0; attempt < wrappers.size(); ++attempt)
            {
                const FreeWrapper& wrapper = wrappers[attempt];
                CSigEntry bound;
                std::string wrapperError;
                // LAMGEN: a template returning a closure class (std.for_each returns its functor) binds
                // through a void adapter releasing the result into a CFlat closure slot (TPL_CLOSURE_VALUE).
                std::string freeAdapterName;
                TypeAndValue freeAdapterType;
                bool wrapperRequested = RequestGeneratedCxxWrapper(group, wrapper.source, wrapper.name,
                                                                   freeRequestTag, bound, wrapperError);
                if (!wrapperRequested && !adlCall && braceGroups.empty()
                    && wrapperError.find("return type '__cflat_closure<") != std::string::npos)
                {
                    const auto closureSources = CxxClosureResultSources(arguments);
                    for (size_t source = 0; source < closureSources.size() && !wrapperRequested; ++source)
                    {
                        freeAdapterType = CxxClosureResultTypeOf(*closureSources[source]);
                        const std::string adapterName = wrapper.name + "_cv"
                            + (closureSources.size() > 1 ? "_c" + std::to_string(source) : std::string());
                        std::string adapterSource = wrapper.source
                            + "extern \"C\" __attribute__((weak)) void " + adapterName + "(";
                        std::string forward;
                        for (size_t i = 0; i < parameterSpellings.size(); ++i)
                        {
                            const std::string pi = "p" + std::to_string(i);
                            adapterSource += namedParameter(parameterSpellings[i], pi) + ", ";
                            forward += (i != 0 ? ", " : "") + std::string("static_cast<decltype(") + pi
                                + ") &&>(" + pi + ")";
                        }
                        const std::string out = "p" + std::to_string(parameterSpellings.size());
                        adapterSource += "void *" + out + ") { auto result = " + wrapper.name + "(" + forward
                            + "); ";
                        if (closureSources.size() > 1)
                            adapterSource += "static_assert(__is_same(decltype(result), __cflat_closure<"
                                + closureSources[source]->RareFields.get().CxxClosureSignature + ">)); ";
                        adapterSource += "result.release_to(" + out + "); }\n";
                        CSigEntry valueBound;
                        std::string valueError;
                        if (RequestGeneratedCxxWrapper(group, adapterSource, adapterName, "FREE_CLOSURE_VALUE",
                                                       valueBound, valueError))
                        {
                            bound = std::move(valueBound);
                            freeAdapterName = adapterName;
                            wrapperRequested = true;
                        }
                    }
                }
                if (!wrapperRequested)
                {
                    if (typeDefaultTrailing)
                    {
                        const int scopeScore = cxxProbeScopeScore(group.primary, wrapperError);
                        if (shouldReplaceCxxProbeError(scopeScore, attempt, wrapperError))
                        {
                            if (deferredPlaceGuards.empty())
                                lastError = typeDefaultNoCtorError(wrapperError);
                            else
                            {
                                lastError = FirstCxxErrorLine(wrapperError);
                                if (lastError.find("_list_narrowing") != std::string::npos)
                                    lastError = "a brace-list element narrows in list-initialization";
                                for (const DeferredPlaceGuard& guard : deferredPlaceGuards)
                                    if (lastError.find(wrapper.name + "_place" + std::to_string(guard.index))
                                        != std::string::npos)
                                        placeGuardError = std::format("'default' in the '?:' argument {} of C++ '{}' takes "
                                                "the class of its other arm ('{}'), but the '{}' overload clang "
                                                "selects does not take that class there; the parameter is not known "
                                                "before the call, so give 'default' its type explicitly",
                                                guard.index + 1, functionName, guard.cflatType, functionName);
                            }
                            lastErrorScopeScore = scopeScore;
                        }
                        lastCxxRequestClangRejected_ = true;
                        lastCxxRequestNoViableAtRequest_ = lastCxxWrapperNoViableAtRequest_;
                        continue;
                    }
                    // A literal retry can expose availability hidden by forwarding's consteval error.
                    // A group missing a scope segment of the path ranks below one that resolved it.
                    const int scopeScore = cxxProbeScopeScore(group.primary, wrapperError);
                    if (shouldReplaceCxxProbeError(scopeScore, attempt, wrapperError))
                    {
                        lastError = FirstCxxErrorLine(wrapperError);
                        lastErrorScopeScore = scopeScore;
                        if (lastError.find("_list_narrowing") != std::string::npos)
                            lastError = "a brace-list element narrows in list-initialization";
                        for (const DeferredPlaceGuard& guard : deferredPlaceGuards)
                            if (lastError.find(wrapper.name + "_place" + std::to_string(guard.index))
                                != std::string::npos)
                                placeGuardError = std::format("'default' in the '?:' argument {} of C++ '{}' takes "
                                        "the class of its other arm ('{}'), but the '{}' overload clang "
                                        "selects does not take that class there; the parameter is not known "
                                        "before the call, so give 'default' its type explicitly",
                                        guard.index + 1, functionName, guard.cflatType, functionName);
                        lastCxxRequestClangRejected_ = true;
                        lastCxxRequestNoViableAtRequest_ = lastCxxWrapperNoViableAtRequest_;
                    }
                    continue;
                }
                selectedCalleeIsTemplate = !bound.selectedCalleeTemplateArgs.empty();
                if (bound.ret.IsFunctionPointer && cxxMacroCallWrappers_.count(wrapper.name) != 0)
                {
                    // `int (*&)(int)` is a slot, `int (&)(int)` a function.
                    const std::string declarator = CxxOutermostDeclarator(bound.retSpelling);
                    if (declarator == "*&" || declarator == "&" || declarator == "&&")
                        cxxMacroFunctionResults_[wrapper.name] = declarator == "*&";
                }
                // T518: the selected callee's parameter must be `default`'s class, not a conversion target.
                for (const DeferredPlaceGuard& guard : deferredPlaceGuards)
                    if (guard.index >= bound.conditionalArgumentKinds.size()
                        || bound.conditionalArgumentKinds[guard.index] != '=')
                    {
                        // REFDEF: a no-sibling copy in a non-plain call form keeps master's call-form text.
                        error = nonPlainCallForm
                            ? std::format("a '?:' argument of C++ '{}' cannot be checked against its parameter "
                                          "type in this call form", functionName)
                            : std::format("'default' in the '?:' argument {} of C++ '{}' takes the class of "
                                          "its other arm ('{}'), but the '{}' overload clang selects does not "
                                          "take that class there; the parameter is not known before the call, "
                                          "so give 'default' its type explicitly",
                                          guard.index + 1, functionName, guard.cflatType, functionName);
                        return false;
                    }
                if (IsCxxClosureReferenceResult(bound.retSpelling)
                    && std::any_of(arguments.begin(), arguments.end(), [](const NamedVariable& argument) {
                           return !argument.RareFields.get().CxxClosureSignature.empty();
                       }))
                {
                    error = CxxClosureReferenceResultRefusal(functionName);
                    return false;
                }
                const bool hasClosureArgument = std::any_of(arguments.begin(), arguments.end(),
                    [](const NamedVariable& argument) {
                        // A closure variable is its own caller-frame slot; only a temporary dangles.
                        return !argument.RareFields.get().CxxClosureSignature.empty() && !argument.CxxClosureBorrowed;
                    });
                if (hasClosureArgument && HasCxxForwardingReferenceTemplate(functionName)
                    && !bound.ret.Pointer && !bound.ret.IsFunctionPointer
                    && IsCxxRecord(bound.ret.TypeName))
                {
                    EnsureCxxRecordProjected(bound.ret.TypeName, false);
                    const bool storesClosureReference =
                        CxxRecordStoresForwardedClosureReference(bound.ret.TypeName,
                            bound.retSpelling.find("__cflat_closure<") != std::string::npos);
                    if (storesClosureReference)
                    {
                        error = std::format("cannot forward a CFlat closure to C++ '{}': its result "
                            "stores a reference to the forwarding argument, and CFlat cannot provide "
                            "the required caller-owned C++ closure slot", functionName);
                        return false;
                    }
                }
                /*
                 * Clang converted a scalar operand into a temporary of the WRAPPER's frame for
                 * the selected operator's `const S&`: re-spell that formal as `const S&` so the
                 * caller's slot is the temporary (an expression template keeps the reference).
                 */
                std::vector<CxxScalarRetarget> retarget;
                FreeWrapper retargeted;
                if (infix && PlanCxxOperatorScalarRetarget(bound, arguments, infixOperator, retarget))
                {
                    const std::vector<std::string> sourceSpellings = parameterSpellings;
                    std::vector<std::string> calls = wrapper.calls;
                    for (const CxxScalarRetarget& entry : retarget)
                    {
                        parameterSpellings[entry.index] = "const " + entry.spelling + " &";
                        calls[entry.index] = "p" + std::to_string(entry.index);
                    }
                    retargeted = makeWrapper(calls, attempt != 0);
                    parameterSpellings = sourceSpellings;
                    bool known = false;
                    if (auto fit = functionTable.find(retargeted.bindName); fit != functionTable.end())
                        for (const auto& symbol : fit->second)
                            known = known || (symbol.External && symbol.UniqueName == retargeted.name);
                    if (known)
                    {
                        StageCxxOperatorScalarArguments(arguments, retarget);
                        registeredName = retargeted.bindName;
                        lastCxxFreeWrapperLinkage_ = retargeted.name;
                        cxxFreeWrapperGroups_[retargeted.name] = { group.primary, group.dependencyGroups };
                        return true;
                    }
                    CSigEntry retargetBound;
                    if (!RequestGeneratedCxxWrapper(group, retargeted.source, retargeted.name,
                                                     freeRequestTag, retargetBound, wrapperError))
                    {
                        const int scopeScore = cxxProbeScopeScore(group.primary, wrapperError);
                        if (shouldReplaceCxxProbeError(scopeScore, attempt, wrapperError))
                        {
                            lastError = FirstCxxErrorLine(wrapperError);
                            lastErrorScopeScore = scopeScore;
                            lastCxxRequestClangRejected_ = true;
                            lastCxxRequestNoViableAtRequest_ = lastCxxWrapperNoViableAtRequest_;
                        }
                        continue;
                    }
                    bound = std::move(retargetBound);
                    StageCxxOperatorScalarArguments(arguments, retarget);
                }
                // A literal's decayed pointer bound by the winner's `X *const &` moves to the caller.
                FreeWrapper literalRetargeted;
                bool literalRetarget = false;
                if (retarget.empty() && !literalArrayParams.empty())
                {
                    std::vector<std::string> calls = wrapper.calls;
                    std::string boundName = wrapper.name;
                    std::string retargetError;
                    if (!RetargetCxxLiteralPointerTemporaries(
                            bound, literalArrayParams, parameterSpellings, calls,
                            [&](const std::vector<std::string>& retargetCalls, std::string& name) {
                                literalRetargeted = makeWrapper(retargetCalls, attempt != 0);
                                name = literalRetargeted.name;
                                return literalRetargeted.source;
                            },
                            [&](const std::string& name, const std::string& input, CSigEntry& out,
                                std::string& requestError) {
                                return RequestGeneratedCxxWrapper(group, input, name, freeRequestTag, out,
                                                                  requestError);
                            },
                            functionName, boundName, retargetError))
                    {
                        error = std::move(retargetError);
                        return false;
                    }
                    literalRetarget = boundName != wrapper.name;
                    if (literalRetarget)
                        if (auto fit = functionTable.find(literalRetargeted.bindName);
                            fit != functionTable.end())
                            for (const auto& symbol : fit->second)
                                if (symbol.External && symbol.UniqueName == literalRetargeted.name)
                                {
                                    registeredName = literalRetargeted.bindName;
                                    lastCxxFreeWrapperLinkage_ = literalRetargeted.name;
                                    cxxFreeWrapperGroups_[literalRetargeted.name] =
                                        { group.primary, group.dependencyGroups };
                                    return true;
                                }
                }
                const FreeWrapper& chosen = literalRetarget ? literalRetargeted
                    : retarget.empty() ? wrapper : retargeted;
                /*
                 * A list materialized in the wrapper dies when it returns, where C++ keeps it to
                 * the end of the caller's full-expression. When the result can carry an address
                 * (WrapperResultBorrowsBraceList) the call is re-bound through a second wrapper
                 * over CALLER-frame arrays: the caller allocates each list's `E[N]`, the wrapper
                 * constructs the elements there and passes an initializer_list over them, and
                 * the caller destroys them as a statement temporary. Refused if that fails.
                 */
                if (!braceGroups.empty() && bound.resultBorrowsBraceList)
                {
                    std::string ret = bound.retSpelling;
                    while (!ret.empty() && std::isspace((unsigned char)ret.back())) ret.pop_back();
                    if (retarget.empty())
                    {
                        std::string backedError;
                        switch (bindBraceBacked(group, bound, wrapper, backedError, false))
                        {
                        case 1: return true;
                        case -1:
                            error = std::format("C++ '{}' called with a brace list could not be "
                                                "bound over caller-frame list storage (clang: {})",
                                                functionName, backedError);
                            return false;
                        default: break;
                        }
                    }
                    error = std::format("C++ '{}' called with a brace list returns '{}', which "
                                        "can hold an address and so may refer into the list's "
                                        "temporary storage; CFlat can keep a brace list alive in "
                                        "the calling frame only when it reaches the callee as its "
                                        "std::initializer_list argument of a CFlat-mappable element type",
                                        functionName, ret);
                    lastCxxBraceLifetimeRefused_ = true;
                    return false;
                }
                /*
                 * A result that cannot refer into the list still lets a NON-TRIVIAL element's
                 * destruction be observed by the rest of the full-expression: back such lists
                 * in the caller too when possible, else keep the single wrapper.
                 */
                if (!braceGroups.empty() && retarget.empty()
                    && !bound.braceListElementSpellings.empty())
                {
                    std::string backedError;
                    if (bindBraceBacked(group, bound, wrapper, backedError, true) == 1) return true;
                }
                // Marker from CClangExtract's BraceTemporaryHasNontrivialElements: the list became
                // an array/aggregate/container temporary of non-trivial elements in the wrapper.
                if (!braceGroups.empty()
                    && std::find(bound.braceListElementSpellings.begin(),
                                 bound.braceListElementSpellings.end(),
                                 "#nontrivial-brace-temporary")
                           != bound.braceListElementSpellings.end())
                {
                    error = std::format("C++ '{}' called with a brace list that becomes an array, "
                                        "aggregate or container temporary of non-trivially "
                                        "destructible or copyable elements: CFlat would destroy "
                                        "them before the end of the expression; pass a named "
                                        "local array or aggregate instead", functionName);
                    lastCxxBraceLifetimeRefused_ = true;
                    return false;
                }
                for (size_t argumentIndex : functionPointerCallerSlots)
                    if (argumentIndex < bound.params.size() && argumentIndex < arguments.size())
                    {
                        bound.params[argumentIndex] = arguments[argumentIndex].TypeAndValue;
                        if (bound.params[argumentIndex].TypeName.empty())
                            bound.params[argumentIndex].TypeName = "__c_fn_ptr";
                        bound.params[argumentIndex].IsFunctionPointer = true;
                    }
                for (const auto& [parameterIndex, slotType] : constructionFunctionPointerSlots)
                    if (parameterIndex < bound.params.size())
                    {
                        bound.params[parameterIndex] = slotType;
                        if (bound.params[parameterIndex].TypeName.empty())
                            bound.params[parameterIndex].TypeName = "__c_fn_ptr";
                        bound.params[parameterIndex].IsFunctionPointer = true;
                    }
                if (!freeAdapterName.empty() && &chosen != &wrapper)
                {
                    error = "a C++ closure result with this call form is not supported";
                    return false;
                }
                bound.name = chosen.bindName;
                RegisterCSignatures({ bound }, group.headers.front());
                if (!freeAdapterName.empty())
                    if (auto fit = functionTable.find(chosen.bindName); fit != functionTable.end())
                        for (auto& symbol : fit->second)
                            if (symbol.External && symbol.UniqueName == freeAdapterName
                                && symbol.CxxClosureResult == FunctionSymbol::CxxClosureResultKind::None)
                            {
                                if (symbol.Parameters.empty())
                                {
                                    error = "the closure result adapter has no output slot";
                                    return false;
                                }
                                symbol.Parameters.pop_back();
                                symbol.ReturnsOwned = true;
                                symbol.ReturnsAlias = false;
                                symbol.ReturnType = freeAdapterType;
                                symbol.CxxClosureResult = FunctionSymbol::CxxClosureResultKind::Value;
                            }
                const std::string linkageName = freeAdapterName.empty() ? chosen.name : freeAdapterName;
                if (auto fit = functionTable.find(chosen.bindName); fit != functionTable.end())
                    for (const auto& symbol : fit->second)
                        if (symbol.External && symbol.UniqueName == linkageName)
                        {
                            registeredName = chosen.bindName;
                            lastCxxFreeWrapperLinkage_ = linkageName;
                            cxxFreeWrapperGroups_[linkageName] = { group.primary, group.dependencyGroups };
                            if (!infix && !unaryOperator && !adlCall)
                                cxxTemplateOwnerGroup_[cxxBase] = primary;
                            return true;
                        }
                lastError = "the generated wrapper could not be registered";
                lastCxxRequestClangRejected_ = false;
                break;
            }
        }

        if (typeDefaultTrailing)
        {
            if (!deferredPlaceGuards.empty() && !lastError.empty())
                error = !placeGuardError.empty() ? placeGuardError
                    : typeDefaultNoCtorError(lastError);
            else
                error = lastError.empty() ? typeDefaultTargetError : lastError;
            return false;
        }
        if (infix || unaryOperator || adlCall)
        {
            error = lastError.empty() ? std::string("no C++ import declares it")
                                      : "clang: " + lastError;
            return false;
        }
        if (functionMacro)
        {
            // `offsetof(S, m)`: a function-like macro whose arguments are no values.
            error = std::format("C++ macro '{}' cannot be called with these arguments", functionName);
            if (!lastError.empty()) error += " (clang: " + lastError + ")";
            return false;
        }
        if (!placeGuardError.empty())
        {
            // REFDEF: a no-sibling copy in a non-plain call form keeps master's call-form refusal text.
            error = nonPlainCallForm && !deferredPlaceGuards.empty()
                ? std::format("a '?:' argument of C++ '{}' cannot be checked against its parameter type "
                              "in this call form", functionName)
                : placeGuardError;
            return false;
        }
        // clang found the name but could not bind it (a nested ctor or call argument refused):
        // its reason is the cause, not "not a member of namespace".
        if (!lastError.empty() && !lastError.starts_with("no member named "))
        {
            error = std::format("C++ free function '{}' could not be bound (clang: {})",
                                shownFunctionName, lastError);
            return false;
        }
        const size_t missingDot = functionName.rfind('.');
        const std::string missingMember = functionName.substr(missingDot + 1);
        const std::string missingNamespace = SpellNestedOwnerKey(*this, memberCall ? memberOwnerType
            : functionName.substr(0, missingDot));
        error = std::format("'{}' is not a member of namespace '{}' (C++ free function '{}' "
                            "could not be bound", missingMember, missingNamespace, shownFunctionName);
        if (!lastError.empty()) error += " (clang: " + lastError + ")";
        error += ")";
        return false;
}

// ONE place that decides a pointer-shaped argument (object pointer, nullptr, function designator,
// `&fn`, function pointer value) against a parameter, from the parameter's resolved type.
bool LLVMBackend::CxxFunctionValueSpelling(const NamedVariable& arg, std::string& spelling) const
{
    const llvm::Function* function = llvm::dyn_cast_or_null<llvm::Function>(arg.Primary);
    if (function == nullptr)
    {
        // A C++ function pointer result reaches CFlat wrapped in its thunk pair; the call is inside.
        const llvm::Value* origin = arg.Primary;
        while (auto* insert = llvm::dyn_cast_or_null<llvm::InsertValueInst>(origin))
            origin = insert->getInsertedValueOperand();
        if (auto* call = llvm::dyn_cast_or_null<llvm::CallBase>(origin))
            function = call->getCalledFunction();
    }
    if (function == nullptr) return false;
    const FunctionSymbol* symbol = FindSymbolForFunction(function);
    if (symbol == nullptr || !symbol->IsCxx) return false;
    auto found = cxxFunctionSignatures_.find(symbol->SourceName);
    if (found == cxxFunctionSignatures_.end()) return false;
    for (const auto& raw : found->second)
    {
        if (raw.linkageName != symbol->UniqueName || symbol->Variadic) continue;
        if (llvm::isa<llvm::Function>(arg.Primary))
        {
            spelling = raw.retSpelling + " (*)(";
            for (size_t i = 0; i < raw.paramSpellings.size(); ++i)
                spelling += (i == 0 ? "" : ", ") + raw.paramSpellings[i];
            spelling += ")";
        }
        else
            spelling = raw.retSpelling;
        return !spelling.empty();
    }
    return false;
}

// The C++ overload set a function-name argument names. False when the compiler cannot say.
bool LLVMBackend::CxxFunctionNameOverloads(const NamedVariable& arg,
    std::vector<const FunctionSymbol*>& overloads, bool& hasTemplate)
{
    overloads.clear();
    hasTemplate = false;
    if (arg.Storage != nullptr) return false;
    auto found = functionTable.end();
    if (!arg.CallerName.empty()) found = functionTable.find(ResolveQualifiedName(arg.CallerName));
    if (found == functionTable.end())
        if (auto* function = llvm::dyn_cast_or_null<llvm::Function>(arg.Primary))
            if (const auto* symbol = FindSymbolForFunction(function))
                found = functionTable.find(symbol->SourceName);
    if (found == functionTable.end() || found->second.empty()) return false;
    // functionTable holds no templates: such a set is complete only for an exact non-template match.
    hasTemplate = cxxFunctionTemplates_.contains(found->first);
    for (const FunctionSymbol& symbol : found->second)
    {
        if (!symbol.IsCxx) { overloads.clear(); return false; }
        overloads.push_back(&symbol);
    }
    return true;
}

// The clang spellings of one overload; a static member lives in its record, not the function table.
bool LLVMBackend::CxxFunctionSymbolSpellings(const FunctionSymbol& symbol, std::string& result,
    std::vector<std::string>& parameters, bool& isNoexcept) const
{
    if (auto found = cxxFunctionSignatures_.find(symbol.SourceName); found != cxxFunctionSignatures_.end())
        for (const auto& raw : found->second)
            if (raw.linkageName == symbol.UniqueName)
            {
                result = raw.retSpelling;
                parameters = raw.paramSpellings;
                isNoexcept = raw.isNoexcept;
                return !result.empty();
            }
    const size_t dot = symbol.SourceName.rfind('.');
    if (dot == std::string::npos) return false;
    auto record = cxxRecordEntries_.find(symbol.SourceName.substr(0, dot));
    if (record == cxxRecordEntries_.end()) return false;
    for (const auto& member : Pin(record->second.members))
        if (member.linkageName == symbol.UniqueName
            && member.kind == cflat_cinterop::RawCxxMember::StaticMethod)
        {
            result = member.retType;
            parameters = member.paramTypes;
            isNoexcept = member.isNoexcept;
            return !result.empty();
        }
    return false;
}

LLVMBackend::CxxPointerArgumentFit LLVMBackend::ClassifyCxxPointerArgument(const NamedVariable& arg,
    const std::string& spelling)
{
    using Kind = CxxPointerArgumentFit::Kind;
    const CxxPointerArgumentFit notApplicable{ Kind::NotApplicable, 0, false };
    const CxxPointerArgumentFit notViable{ Kind::NotViable, 0, false };
    const CxxPointerArgumentFit unranked{ Kind::Unranked, 0, false };
    if (spelling.empty() || IsCxxFixedArrayArgument(arg)) return notApplicable;
    const TypeAndValue& tv = arg.TypeAndValue;
    auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(arg.Primary);
    if (tv.IsArrayView || IsImportedEnumeratorStorage(arg.Storage)
        || (constant != nullptr && IsStringLiteralConstant(constant)))
        return notApplicable;
    const bool functionObject = llvm::isa_and_nonnull<llvm::Function>(arg.Primary);
    std::vector<const FunctionSymbol*> overloads;
    bool overloadTemplate = false;
    const bool namedSet = (functionObject || arg.Primary == nullptr)
        && CxxFunctionNameOverloads(arg, overloads, overloadTemplate);
    const bool functionName = functionObject || namedSet;
    const bool designator = functionName && !arg.IsCxxAddressOfFunction;
    std::vector<FuncPtrComponent> valueSignature;
    TypeAndValue functionValueType = tv;
    if (functionObject)
    {
        // A CFlat function or lambda binds by its own rules; only a C++ function is judged here.
        const auto* symbol = FindSymbolForFunction(llvm::cast<llvm::Function>(arg.Primary));
        if (symbol == nullptr || !symbol->IsCxx) return notApplicable;
        functionValueType = FuncPtrSigOfSymbol(*symbol);
    }
    const bool functionValue = functionName || FuncPtrSignatureOf(tv, valueSignature);
    const bool nullLiteral = !functionValue && IsCxxNullTypedArgument(arg);
    const bool objectPointer = !functionValue && !nullLiteral && tv.Pointer && !tv.IsFunctionPointer;
    if (!functionValue && !nullLiteral && !objectPointer) return notApplicable;

    const bool functionReference = CxxSpellingIsFunctionReference(spelling);
    TypeAndValue parameter;
    // A name against a declarator returning a function pointer or reference: nothing judges it.
    size_t firstDeclarator = spelling.find("(*");
    firstDeclarator = std::min(firstDeclarator, spelling.find("(&"));
    const bool nestedReturn = functionName && firstDeclarator != std::string::npos
        && firstDeclarator + 2 < spelling.size() && spelling[firstDeclarator + 2] == '(';
    if (!functionReference && !nestedReturn)
    {
        if (!MapCTypeToTypeAndValue(spelling, parameter, true)) return notApplicable;
        MarkCxxReferenceField(spelling, parameter, true);
    }
    const bool reference = parameter.IsAlias || parameter.IsRvalueRef;
    const bool rvalueReference = parameter.IsRvalueRef;
    const bool constReference = reference && parameter.CxxConstRef();
    const bool mutableLvalueReference = reference && !rvalueReference && !constReference;
    // A function value against one function-typed slot: the clang spellings when both are known.
    auto functionSignatureFit = [&]() -> CxxPointerArgumentFit {
        // The declarator holds any `const` and `&` of a reference to a function pointer or function.
        std::string parameterSpelling = spelling;
        std::string signatureText = spelling;
        size_t open = parameterSpelling.find("(*");
        if (open == std::string::npos) open = parameterSpelling.find("(&");
        if (open != std::string::npos)
            if (size_t close = parameterSpelling.find(')', open); close != std::string::npos)
            {
                parameterSpelling.replace(open, close - open + 1, "(*)");
                signatureText.erase(open, close - open + 1);
            }
        const std::string wanted = SqueezeCxxSpelling(parameterSpelling);
        bool judgeable = true;
        if (functionName)
        {
            // Any overload of the set with this exact type settles it. A parameter's top-level
            // const is not part of a function's type; noexcept is, and a noexcept function
            // converts to the plain function pointer.
            judgeable = !overloads.empty() && !overloadTemplate;
            for (const FunctionSymbol* symbol : overloads)
            {
                std::string result;
                std::vector<std::string> parameters;
                bool isNoexcept = false;
                if (symbol->Variadic || !CxxFunctionSymbolSpellings(*symbol, result, parameters, isNoexcept)
                    || result.find("(*") != std::string::npos || result.find("(&") != std::string::npos)
                {
                    judgeable = false;
                    continue;
                }
                std::string value = result + " (*)(";
                for (size_t i = 0; i < parameters.size(); ++i)
                {
                    std::string one = parameters[i];
                    // A const function-typed parameter maps through CFlat unreliably (`void (*const)(int)`).
                    if (one.find('(') != std::string::npos)
                        judgeable = judgeable && one.find("const") == std::string::npos;
                    else
                    {
                        if (one.find('*') != std::string::npos && one.ends_with("const"))
                        {
                            one.resize(one.size() - 5);
                            while (!one.empty() && one.back() == ' ') one.pop_back();
                        }
                        else if (one.starts_with("const ") && one.find_first_of("*&") == std::string::npos)
                            one.erase(0, 6);
                    }
                    value += (i == 0 ? "" : ", ") + one;
                }
                value += ")";
                const std::string plain = SqueezeCxxSpelling(value);
                if (plain == wanted || (isNoexcept && plain + "noexcept" == wanted))
                    return { Kind::Viable, 0, false };
            }
            judgeable = judgeable && overloads.size() <= 1;
        }
        else
        {
            std::string valueSpelling;
            if (CxxFunctionValueSpelling(arg, valueSpelling))
            {
                const std::string value = SqueezeCxxSpelling(valueSpelling);
                if (value == wanted || value == SqueezeCxxSpelling(spelling))
                    return { Kind::Viable, 0, false };
            }
        }
        // Unequal text proves nothing (nested declarators, adjusted parameters); only the mapped
        // signature of a value known to be this one function can.
        if (judgeable && !nestedReturn && !functionReference
            && FuncPtrSignaturesProvablyDiffer(parameter, functionValueType))
            return notViable;
        // A pointee const that differs is a different function type: no conversion reaches it.
        std::string valueSpelled;
        std::string slotSpelled;
        if (judgeable && functionName && !nestedReturn && !functionReference
            && FuncPtrPointeeConstDiffers(functionValueType, parameter, valueSpelled, slotSpelled))
            return notViable;
        // `const`, `&&` and `long long` do not survive the CFlat mapping, so equal signatures may be
        // different C++ types. A plain `&` is left out: it is how `FP v` beside `f(FP, ...)` binds.
        auto isIdentifierChar = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
        bool holdsConst = false;
        for (size_t at = signatureText.find("const"); at != std::string::npos && !holdsConst;
             at = signatureText.find("const", at + 1))
            holdsConst = (at == 0 || !isIdentifierChar(signatureText[at - 1]))
                && (at + 5 >= signatureText.size() || !isIdentifierChar(signatureText[at + 5]));
        CxxPointerArgumentFit result = unranked;
        result.erasedSignature = holdsConst || signatureText.find("&&") != std::string::npos
            || signatureText.find("long long") != std::string::npos;
        return result;
    };
    if (functionReference)
    {
        if (!designator && !IsCxxFunctionCallResultArgument(arg)
            && !arg.IsCxxFunctionReferenceValue) return notViable;
        return functionSignatureFit();
    }
    if (nestedReturn) return functionSignatureFit();
    if (parameter.IsFunctionPointer && !parameter.Rare.get().FuncPtrReturnTypeName.empty())
    {
        if (objectPointer) return notViable;
        if (nullLiteral) return mutableLvalueReference ? notViable : CxxPointerArgumentFit{ Kind::Viable, 2, false };
        const bool lvalueValue = !functionName && !arg.IsRvalue && arg.CxxLvalueKind != 0
            && arg.CxxLvalueKind != 3;
        if ((mutableLvalueReference && !lvalueValue) || (rvalueReference && lvalueValue)) return notViable;
        return functionSignatureFit();
    }
    // A mapped `T&` carries Pointer for its ABI; only a reference to a pointer has a pointer referent.
    if (parameter.Pointer && (!reference || parameter.IsCxxRefToPointer))
    {
        if (functionValue) return notViable;
        if (reference) return notApplicable;     // a reference to a pointer is judged by its own rules
        if (nullLiteral) return { Kind::Viable, 2, false };
        const int fromDepth = tv.ValuePointerDepth();
        const int toDepth = parameter.ValuePointerDepth();
        const bool dropsPointeeConst = fromDepth == 1 && toDepth == 1 && tv.PointeeConstBit()
            && (CxxSpellingPointeeConstMask(spelling, 1) & 1u) == 0;
        if (parameter.TypeName == "void" && toDepth == 1)
            return dropsPointeeConst ? notViable : CxxPointerArgumentFit{ Kind::Viable, 2, false };
        const std::string fromName = ResolveTypeAlias(tv.TypeName.empty() ? arg.InferSourceTypeName.get() : tv.TypeName);
        const std::string toName = ResolveTypeAlias(parameter.TypeName);
        if (fromName.empty() || IsCxxRecord(fromName) || IsCxxRecord(toName)
            || fromName == "void" || toName == "void")
            return notApplicable;
        if (fromDepth != toDepth) return notViable;
        if (fromName != toName) return notViable;
        if (dropsPointeeConst) return notViable;
        return { Kind::Viable, 0, false };
    }
    // Referent is not a pointer: bool takes the boolean conversion, a known scalar takes nothing.
    TypeAndValue referent = parameter;
    referent.DropCxxRef();
    if (referent.TypeName == "bool")
    {
        if (nullLiteral || mutableLvalueReference) return notViable;
        return { Kind::Viable, 3, true };
    }
    const bool scalar = referent.IsInteger() > 0 || referent.TypeName == "float"
        || referent.TypeName == "double" || referent.TypeName == "longdouble"
        || referent.IsScopedEnum || IsScopedEnumTypeName(referent.TypeName)
        || !ResolveEnumTypeName(referent.TypeName).empty();
    return scalar ? notViable : notApplicable;
}

bool LLVMBackend::RequestCxxFreeBraceCall(const std::string& functionName,
                                          const std::vector<std::string>& explicitArgs,
                                          std::vector<NamedVariable>& arguments,
                                          const std::vector<CxxBraceArgument>& braceArguments,
                                          std::string& registeredName,
                                          std::string& error,
                                          const std::string& memberOwnerType)
{
        error.clear();
        registeredName.clear();
        lastCxxBraceLifetimeRefused_ = false;
        if (braceArguments.empty()) return false;
        std::vector<const CxxBraceArgument*> ordered;
        ordered.reserve(ordered.size() + braceArguments.size());
        for (const auto& brace : braceArguments) ordered.push_back(&brace);
        std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
            return a->argumentIndex < b->argumentIndex;
        });
        std::vector<std::pair<size_t, size_t>> groups;
        size_t shift = 0;
        for (const auto* brace : ordered)
        {
            groups.emplace_back(brace->argumentIndex + shift, brace->elements.size());
            shift += brace->elements.size();
            shift -= 1;
        }
        std::vector<NamedVariable> expanded = arguments;
        std::vector<CxxBraceArgument> elementsOnly = braceArguments;
        for (auto& brace : elementsOnly) brace.wrapperArguments.clear();
        ExpandCxxBraceArguments(expanded, elementsOnly);
        if (!RequestCxxFreeFunction(functionName, explicitArgs, expanded, registeredName, error,
                                    {}, {}, {}, false, groups, memberOwnerType))
            return false;
        arguments = std::move(expanded);
        return true;
}

bool LLVMBackend::GetUniqueCxxBraceFunctionClassElementType(
    const std::string& functionName, size_t parameterIndex, size_t arity, size_t elementCount,
    const std::string& stuckClass, std::string& elementType)
{
        elementType.clear();
        auto signatures = cxxFunctionSignatures_.find(functionName);
        if (signatures == cxxFunctionSignatures_.end()) return false;

        std::string found;
        for (const auto& signature : signatures->second)
        {
            if (!signature.isCxx) continue;
            const size_t fixed = signature.paramSpellings.size();
            if (arity > fixed && !signature.variadic) continue;
            if (arity < fixed)
            {
                bool defaultsCoverOmitted = true;
                for (size_t i = arity; i < fixed; ++i)
                    if (i >= signature.defaultArgs.size()
                        || signature.defaultArgs[i].kind.empty())
                    {
                        defaultsCoverOmitted = false;
                        break;
                    }
                if (!defaultsCoverOmitted) continue;
            }
            if (signature.variadic || parameterIndex >= fixed) return false;
            if (CxxBraceSlotClassElement(signature.paramSpellings[parameterIndex], elementCount, stuckClass,
                    found) < 0)
                return false;
        }
        if (found.empty()) return false;
        elementType = found;
        return true;
}

bool LLVMBackend::CxxClassHasNoConversion(const std::string& type)
{
        std::set<std::string> visited;
        auto none = [&](auto&& self, const std::string& name) -> bool {
            if (!visited.insert(name).second) return true;
            EnsureCxxRecordProjected(name, false);
            auto record = cxxRecordEntries_.find(name);
            if (record == cxxRecordEntries_.end() || record->second.hasConversionTemplate)
                return false;
            for (const auto& member : Pin(record->second.members))
                if (member.isConversion) return false;
            for (const auto& base : record->second.bases)
                if (!self(self, base.name)) return false;
            return true;
        };
        return none(none, type);
}

int LLVMBackend::CxxBraceSlotClassElement(const std::string& parameter, size_t elementCount,
                                          const std::string& stuckClass, std::string& found)
{
        TypeAndValue mapped;
        if (CxxBraceContainerKindOf(parameter) != CxxBraceContainerKind::InitializerList)
        {
            // A scalar or pointer parameter is never initialized from a list of two or more
            // elements, so that overload cannot take this list; any other one might.
            if (elementCount >= 2 && MapCTypeToTypeAndValue(StripCxxRefAndCv(parameter), mapped, true)
                && (mapped.Pointer || (mapped.IsPrimitive() && !IsCxxRecord(mapped.TypeName))))
                return 0;
            return -1;
        }
        const std::string spelling = CxxBraceTargetElementSpelling(parameter);
        if (spelling.empty() || !MapCTypeToTypeAndValue(spelling, mapped, true)
            || mapped.Pointer || mapped.ElemPointer)
            return -1;
        if (!IsCxxRecord(mapped.TypeName))
            return !stuckClass.empty() && mapped.IsPrimitive() ? 0 : -1;
        if (!found.empty() && ResolveTypeAlias(found) != ResolveTypeAlias(mapped.TypeName))
            return -1;
        found = mapped.TypeName;
        return 1;
}

bool LLVMBackend::GetUniqueCxxBraceMethodClassElementType(
    const std::string& ownerType, const std::string& memberName, size_t parameterIndex,
    size_t arity, size_t elementCount, const std::string& stuckClass, std::string& elementType)
{
        elementType.clear();
        auto record = cxxRecordEntries_.find(ownerType);
        if (record == cxxRecordEntries_.end()) return false;
        std::string found;
        for (const auto& member : Pin(record->second.members))
        {
            if (member.name != memberName) continue;
            if (member.kind != cflat_cinterop::RawCxxMember::Instance || member.variadic) return false;
            const size_t fixed = member.paramTypes.size();
            if (arity > fixed) continue;
            bool defaultsCoverOmitted = true;
            for (size_t i = arity; i < fixed; ++i)
                if (i >= member.defaultArgs.size() || member.defaultArgs[i].kind.empty())
                {
                    defaultsCoverOmitted = false;
                    break;
                }
            if (!defaultsCoverOmitted) continue;
            if (parameterIndex == 0 || parameterIndex >= fixed) return false;
            if (CxxBraceSlotClassElement(member.paramTypes[parameterIndex], elementCount, stuckClass, found) < 0)
                return false;
        }
        if (found.empty()) return false;
        elementType = found;
        return true;
}

bool LLVMBackend::GetUniqueCxxBraceConstructorClassElementType(
    const std::string& typeName, size_t parameterIndex, size_t arity, size_t elementCount,
    const std::string& stuckClass, std::string& elementType)
{
        elementType.clear();
        EnsureCxxRecordProjected(typeName, false);
        auto record = cxxRecordEntries_.find(typeName);
        if (record == cxxRecordEntries_.end()) return false;
        std::string found;
        for (const auto& member : Pin(record->second.members))
        {
            if (member.kind != cflat_cinterop::RawCxxMember::Constructor) continue;
            if (member.variadic) return false;
            const size_t fixed = member.paramTypes.size();
            if (arity + 1 > fixed)
            {
                if (fixed != 0 && member.paramTypes.back().ends_with("...")) return false;
                continue;
            }
            bool defaultsCoverOmitted = true;
            for (size_t i = arity + 1; i < fixed; ++i)
                if (i >= member.defaultArgs.size() || member.defaultArgs[i].kind.empty())
                {
                    defaultsCoverOmitted = false;
                    break;
                }
            if (!defaultsCoverOmitted)
            {
                if (member.paramTypes.back().ends_with("...")) return false;
                continue;
            }
            // A template parameter in any position may change which constructor clang picks.
            for (const auto& parameter : member.paramTypes)
                if (parameter.find("type-parameter-") != std::string::npos
                    || parameter.find("value-parameter-") != std::string::npos
                    || parameter.ends_with("..."))
                    return false;
            if (parameterIndex + 1 >= fixed) return false;
            if (CxxBraceSlotClassElement(member.paramTypes[parameterIndex + 1], elementCount, stuckClass,
                    found) < 0)
                return false;
        }
        if (found.empty()) return false;
        elementType = found;
        return true;
}

bool LLVMBackend::RequestCxxBraceFunction(const std::string& functionName,
                                          const std::string& ownerType,
                                          const std::string& memberName,
                                          std::vector<NamedVariable>& arguments,
                                          std::vector<CxxBraceArgument>& braceArguments,
                                          std::string& error, bool inheritedLookup,
                                          bool* inheritedSkipped)
{
        error.clear();
        lastCxxBraceFunctionWrapper_.clear();
        if (inheritedSkipped != nullptr) *inheritedSkipped = false;
        if (braceArguments.empty()) return false;
        // DIAGARG r2: a base-redirected member request that fails leaves master's miss state for the
        // later routes (arguments, braces, error), as if the owner's own record had no candidate.
        std::optional<std::pair<std::vector<NamedVariable>, std::vector<CxxBraceArgument>>> inheritedMiss;
        std::string inheritedMissError;
        auto restoreInheritedMiss = llvm::make_scope_exit([&] {
            if (!inheritedMiss) return;
            arguments = std::move(inheritedMiss->first);
            braceArguments = std::move(inheritedMiss->second);
            error = inheritedMissError;
        });

        for (auto& brace : braceArguments)
            for (auto& element : brace.elements)
            {
                const std::string enumName = ResolveEnumTypeName(element.TypeAndValue.TypeName);
                const bool enumElement = element.TypeAndValue.IsScopedEnum
                    || !element.TypeAndValue.Rare.get().EnumBacking.empty() || !enumName.empty();
                if (enumElement && IsImportedEnumeratorStorage(element.Storage))
                {
                    TypeAndValue scalarType = element.TypeAndValue;
                    scalarType.Pointer = false;
                    scalarType.ElemPointer = false;
                    scalarType.PointerDepth = 0;
                    llvm::Type* valueType = GetType(scalarType);
                    if (valueType != nullptr && valueType->isIntegerTy())
                    {
                        element.Primary = builder->CreateLoad(valueType, element.Storage,
                                                              "cxx.brace.enum.constant");
                        element.BaseType = valueType;
                        element.TypeAndValue = std::move(scalarType);
                        element.IsRvalue = true;
                        const std::string importedLiteral = CxxImportedConstantLiteral(element);
                        if (!importedLiteral.empty() || element.RareFields.engaged())
                            element.RareFields.mut().CxxImportedLiteral = importedLiteral;
                        RecordCxxConstantBraceElement(element, element.Primary);
                        continue;
                    }
                }
                if (element.TypeAndValue.Pointer || element.Primary == nullptr
                    || !element.Primary->getType()->isPointerTy() || !enumElement)
                    continue;
                llvm::Type* valueType = GetType(element.TypeAndValue);
                if (valueType == nullptr || !valueType->isIntegerTy()) continue;
                element.Primary = builder->CreateLoad(valueType, element.Primary, "cxx.brace.enum");
                element.BaseType = valueType;
            }

        struct Candidate
        {
            std::vector<std::string> paramTypes;
            std::string retType;
            std::string target;
            std::vector<std::string> paramNames;
            std::vector<std::string> templatePatternTypes;
            std::string file;
            int line = 1;
            int col = 0;
            bool isNoexcept = false;
            bool isTemplate = false;
            bool hasConstListPattern = false;
            bool instance = false;
            bool isConst = false;
            bool found = false;
        } selected;

        auto fitsBraces = [&](const std::vector<std::string>& params) {
            for (const auto& brace : braceArguments)
                if (brace.parameterIndex >= params.size()) return false;
            return true;
        };
        const bool hasMixedBraceElements = std::any_of(
            braceArguments.begin(), braceArguments.end(),
            [](const CxxBraceArgument& brace) { return brace.hasMixedElements; });
        auto isBareCxxClass = [&](const std::string& spelling) {
            std::string type = TrimCxxBraceType(spelling);
            if (!type.empty() && type.back() == '&')
            {
                type.pop_back();
                while (!type.empty() && std::isspace((unsigned char)type.back())) type.pop_back();
            }
            TypeAndValue mapped;
            return MapCTypeToTypeAndValue(type, mapped, true)
                && !mapped.Pointer && IsCxxRecord(mapped.TypeName);
        };
        auto targetElementSpelling = [&](const std::string& parameter) {
            return CxxBraceContainerElementSpelling(parameter);
        };
        auto classElementsNeedConversion = [&](const CxxBraceArgument& brace,
                                                const std::string& parameter) {
            if (!brace.hasCxxClassElements) return false;
            if (brace.hasNestedBraceElements) return false;
            if (brace.hasMixedElements) return true;
            const std::string target = targetElementSpelling(parameter);
            if (target.empty() || brace.cxxElementType.empty()) return false;
            std::string source;
            return !CxxSpellingForCflatType(brace.cxxElementType, source)
                || source != target;
        };
        auto nonBraceArgumentsFit = [&](const std::vector<std::string>& params,
                                        bool instance) {
            const size_t first = instance ? 1u : 0u;
            if (params.size() < arguments.size()) return false;
            for (size_t i = first; i < arguments.size(); ++i)
            {
                bool isBrace = false;
                for (const auto& brace : braceArguments)
                    if (brace.argumentIndex == i) { isBrace = true; break; }
                if (isBrace || !isBareCxxClass(params[i])) continue;
                const auto& arg = arguments[i];
                if (!arg.TypeAndValue.Pointer && IsCxxRecord(arg.TypeAndValue.TypeName)) continue;
                return false;
            }
            return true;
        };
        auto isCxxBraceListClass = [&](const std::string& parameter) {
            if (CxxBraceParameterIsPointer(parameter)) return false;
            if (isBareCxxClass(parameter)) return true;
            const std::string container = StripCxxRefAndCv(parameter);
            auto known = cxxForeignTypeSpellings_.find(SqueezeCxxSpelling(container));
            return known != cxxForeignTypeSpellings_.end()
                && cxxRecordEntries_.contains(known->second);
        };
        std::map<std::string, std::string> classBraceListElements;
        auto classBraceListElementFor = [&](const std::string& parameter,
                                             CxxBraceContainerKind kind) {
            if (kind != CxxBraceContainerKind::ArrayRef
                && kind != CxxBraceContainerKind::PointerPairClass
                && !isCxxBraceListClass(parameter))
                return std::string();
            const std::string key = StripCxxRefAndCv(parameter);
            auto [it, inserted] = classBraceListElements.try_emplace(key);
            if (inserted) it->second = CxxClassBraceListElement(parameter);
            return it->second;
        };
        // A scalar list the callee can keep a view of - a std::initializer_list parameter, or a
        // class it copy-list-initializes through its own initializer_list<E> constructor - is
        // backed by CALLER-frame storage (a thunk-local list dangles once the thunk returns).
        // Yields that E; empty for any other target, a vector (it copies) included.
        auto scalarBackedElement = [&](const CxxBraceArgument& brace, const std::string& parameter) {
            if (brace.hasCxxClassElements || brace.elements.empty()) return std::string();
            const CxxBraceContainerKind kind = CxxBraceContainerKindOf(parameter);
            if (kind == CxxBraceContainerKind::Vector) return std::string();
            std::string element;
            if (kind == CxxBraceContainerKind::InitializerList)
                element = CxxBraceTargetElementSpelling(parameter);
            else if (kind == CxxBraceContainerKind::Unsupported
                || kind == CxxBraceContainerKind::ArrayRef
                || kind == CxxBraceContainerKind::PointerPairClass)
                element = classBraceListElementFor(parameter, kind);
            else
                return std::string();
            return IsCxxScalarOrBoolBraceElement(element) && CxxBraceElementsAllScalar(brace)
                ? element : std::string();
        };
        auto hasClassPrvalueElement = [&](const CxxBraceArgument& brace) {
            return std::any_of(brace.elements.begin(), brace.elements.end(), [&](const auto& element) {
                return element.IsCxxDirectConstruction
                    || (element.IsRvalue && !element.TypeAndValue.Pointer
                        && !element.TypeAndValue.ElemPointer
                        && IsCxxRecord(element.TypeAndValue.TypeName));
            });
        };
        std::string initializerListRefusal;
        auto bracePriorityFor = [&](const std::vector<std::string>& params,
                                    const std::vector<std::string>& names,
                                    bool hasOverloadSet) -> std::optional<int> {
            int priority = 0;
            for (const auto& brace : braceArguments)
            {
                if (brace.parameterIndex >= params.size()) return std::nullopt;
                const std::string targetParameter = brace.parameterIndex < params.size()
                    ? params[brace.parameterIndex] : std::string();
                const CxxBraceContainerKind kind = CxxBraceContainerKindOf(targetParameter);
                CxxBraceContainerKind effectiveKind = kind;
                if (effectiveKind == CxxBraceContainerKind::Unsupported
                    && isBareCxxClass(targetParameter))
                    effectiveKind = CxxBraceContainerKind::PointerPairClass;
                if (effectiveKind == CxxBraceContainerKind::Unsupported)
                    return std::nullopt;
                if (effectiveKind == CxxBraceContainerKind::InitializerList)
                {
                    if (!brace.elements.empty() && !brace.hasCxxClassElements)
                    {
                        // An enum element converts to no other type (clang): a list of enum E
                        // takes only E elements. A scoped element into a 32-bit scalar is refused
                        // here; other scalar targets report it through the narrowing check.
                        const std::string element = CxxBraceTargetElementSpelling(targetParameter);
                        TypeAndValue elementType;
                        if (!element.empty() && MapCTypeToTypeAndValue(element, elementType, true)
                            && !elementType.Pointer)
                        {
                            const std::string targetEnum = ResolveEnumTypeName(elementType.TypeName);
                            const bool scalarTarget = targetEnum.empty()
                                && elementType.IsInteger() == 32;
                            for (const auto& source : brace.elements)
                            {
                                const std::string sourceEnum = source.TypeAndValue.Pointer
                                    || source.TypeAndValue.ElemPointer ? std::string()
                                    : ResolveEnumTypeName(source.TypeAndValue.TypeName);
                                const bool refused = !targetEnum.empty()
                                    ? sourceEnum != targetEnum
                                    : scalarTarget && (source.TypeAndValue.IsScopedEnum
                                        || IsScopedEnumTypeName(sourceEnum));
                                if (!refused) continue;
                                if (initializerListRefusal.empty())
                                    initializerListRefusal = std::format(
                                        "no overload of '{}' matches the given arguments.",
                                        functionName);
                                return std::nullopt;
                            }
                        }
                    }
                    if (brace.hasCxxClassElements
                        && !classElementsNeedConversion(brace, targetParameter)
                        && (CxxBraceContainerKindOf(targetParameter)
                                != CxxBraceContainerKind::InitializerList
                            || (!hasClassPrvalueElement(brace) && !hasOverloadSet)))
                    {
                        if (initializerListRefusal.empty())
                        {
                            const std::string parameterName = brace.parameterIndex < names.size()
                                && !names[brace.parameterIndex].empty()
                                ? names[brace.parameterIndex]
                                : std::format("#{}", brace.parameterIndex);
                            const std::string element = CxxBraceTargetElementSpelling(targetParameter);
                            initializerListRefusal = std::format(
                                "C++ parameter '{}' of '{}' takes std::initializer_list<{}>, "
                                "which cannot be formed from a materialized CFlat brace list; "
                                "provide an ArrayRef, IListRef or vector overload",
                                parameterName, functionName,
                                element.empty() ? brace.cxxElementType : element);
                        }
                        return std::nullopt;
                    }
                }
                // A backed list converts each element itself, so mixed scalars are fine.
                // NESTAGG: a nested list into a by-value aggregate is formed per leaf (wrapper).
                std::string nestedProbe;
                const bool nestedAggregate = brace.hasNestedBraceElements
                    && effectiveKind == CxxBraceContainerKind::PointerPairClass && !brace.elements.empty()
                    && CxxAggregateFieldCtype(StripCxxRefAndCv(targetParameter), brace.elements.size() - 1,
                                              nestedProbe);
                if (!brace.elements.empty() && !nestedAggregate
                    && !classElementsNeedConversion(brace, targetParameter)
                    && CxxBraceElementSpelling(brace, targetParameter).empty()
                    && scalarBackedElement(brace, targetParameter).empty())
                    return std::nullopt;
                priority = std::max(priority,
                    effectiveKind == CxxBraceContainerKind::ArrayRef ? 0
                    : effectiveKind == CxxBraceContainerKind::Vector ? 1 : 2);
            }
            return priority;
        };
        // The CFlat primitive a C++ element spelling or identity names ("unsigned int" is u32).
        auto primitiveOf = [&](const std::string& spelling) {
            const std::string compact = SqueezeCxxSpelling(StripCxxRefAndCv(spelling));
            const char* integer = CxxCompactIntegerSpellingToCflat(compact);
            return CanonicalPrimitiveTypeName(integer != nullptr ? std::string(integer) : compact);
        };
        auto integerBitsOf = [](const std::string& name) {
            TypeAndValue probe;
            probe.TypeName = name;
            return probe.IsInteger();
        };
        // One braced element against a candidate's element type, ranked as RankCxxConversionSequences
        // ranks an argument: an unscoped enum by its fixed or promoted type, anything else by identity.
        // 0 exact, 1 integral or floating promotion, 2 any other conversion. `certain` drops to false
        // when the rank rests on a spelling this model does not classify (such a tie is never refused).
        auto isArithmeticName = [&](const std::string& name) {
            return name == "bool" || name == "float" || name == "double" || name == "longdouble"
                || name == "long double" || integerBitsOf(name) > 0;
        };
        constexpr size_t kPlainArgumentNotViable = 1000;
        bool explicitListCtorConversionRejected = false;
        auto isPrimitiveBraceElement = [](const NamedVariable& source) {
            llvm::Type* type = source.Primary != nullptr ? source.Primary->getType()
                                                          : source.BaseType;
            return source.TypeAndValue.IsPrimitive()
                || (type != nullptr && (type->isIntegerTy() || type->isFloatingPointTy()));
        };
        // A class that provably converts to no scalar: its record and every base are known and
        // declare no conversion function (template or not). Anything unknown is not proof.
        auto classHasNoConversion = [&](const std::string& type) { return CxxClassHasNoConversion(type); };
        auto scalarClassCtorViable = [&](const std::string& target, const NamedVariable& source,
                                         bool& certain) {
            const CxxClassInfo* info = GetCxxClassInfoWithConstructors(target);
            if (info == nullptr || info->hasCtorTemplate || source.TypeAndValue.IsScopedEnum)
            {
                certain = false;
                return false;
            }
            size_t matches = 0;
            bool unknown = false;
            bool explicitScalarCtorMatch = false;
            for (const auto& ctor : info->constructors)
            {
                if (ctor.isDeleted || ctor.access != cflat_cinterop::AccessPublic
                    || ctor.isCopyCtor || ctor.isMoveCtor || ctor.params.size() < 2)
                    continue;
                bool defaults = true;
                for (size_t i = 2; i < ctor.params.size(); ++i)
                    if (i >= ctor.defaultArgs.size() || ctor.defaultArgs[i].kind.empty())
                        defaults = false;
                if (!defaults) continue;
                const TypeAndValue& parameter = ctor.params[1];
                if (ctor.isExplicit)
                {
                    if (!parameter.Pointer && !parameter.ElemPointer
                        && ResolveEnumTypeName(parameter.TypeName).empty()
                        && parameter.IsPrimitive() && isPrimitiveBraceElement(source))
                        explicitScalarCtorMatch = true;
                    continue;
                }
                // C++ record references are represented as pointers in the bridge metadata.
                if (IsCxxRecord(parameter.TypeName)) continue;
                if (parameter.Pointer || parameter.ElemPointer)
                {
                    unknown = true;
                    continue;
                }
                const std::string parameterEnum = ResolveEnumTypeName(parameter.TypeName);
                if (!parameterEnum.empty())
                {
                    const std::string sourceEnum = source.TypeAndValue.Pointer
                            || source.TypeAndValue.ElemPointer
                        ? std::string()
                        : ResolveEnumTypeName(source.TypeAndValue.TypeName);
                    if (sourceEnum != parameterEnum) continue;
                    ++matches;
                    continue;
                }
                if (!parameter.IsPrimitive() || parameter.IsScopedEnum)
                {
                    unknown = true;
                    continue;
                }
                if (parameter.IsCxxRef() && !parameter.CxxConstRef() && source.IsRvalue) continue;
                if (parameter.IsCxxRef() && !parameter.CxxConstRef() && source.TypeAndValue.IsConstObject())
                    continue;
                if (parameter.IsRvalueRef && !source.IsRvalue) continue;
                ++matches;
            }
            if (matches != 0)
            {
                certain = matches == 1;
                return true;
            }
            certain = !unknown;
            if (certain && explicitScalarCtorMatch)
                explicitListCtorConversionRejected = true;
            return false;
        };
        auto elementRank = [&](const NamedVariable& e, const std::string& to, bool& certain) -> size_t {
            const TypeAndValue& tv = e.TypeAndValue;
            const bool importedEnumValue = IsImportedEnumeratorStorage(e.Storage);
            const std::string key = (tv.Pointer || tv.ElemPointer) && !importedEnumValue
                ? std::string() : ResolveEnumTypeName(tv.TypeName);
            TypeAndValue mappedTarget;
            const bool targetMapped = MapCTypeToTypeAndValue(to, mappedTarget, true);
            const std::string targetEnum = ResolveEnumTypeName(
                targetMapped ? mappedTarget.TypeName : to);
            if (!key.empty() && !targetEnum.empty() && key == targetEnum) return 0;
            if (targetMapped && (mappedTarget.Pointer || mappedTarget.ElemPointer))
            {
                if (IsCxxNullTypedArgument(e)) return 2;
                if (tv.Pointer || tv.ElemPointer)
                {
                    const CxxPointerArgumentFit fit = ClassifyCxxPointerArgument(e, to);
                    if (fit.kind == CxxPointerArgumentFit::Kind::NotViable)
                        return kPlainArgumentNotViable;
                    if (fit.kind == CxxPointerArgumentFit::Kind::Viable) return fit.rank;
                    certain = false;
                    return 2;
                }
                if (!tv.Pointer && !tv.ElemPointer && IsCxxRecord(tv.TypeName))
                {
                    if (classHasNoConversion(tv.TypeName)) return kPlainArgumentNotViable;
                    certain = false;
                    return 3;
                }
                llvm::Type* sourceType = e.Primary != nullptr ? e.Primary->getType() : e.BaseType;
                if (tv.IsInteger() > 0 || (sourceType != nullptr && sourceType->isIntegerTy()))
                {
                    if (auto* integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(e.Primary);
                        integer != nullptr && !integer->isZero())
                        return kPlainArgumentNotViable;
                    // OVBRACE: a runtime integer is no null pointer constant ([conv.ptr]); unfolded and
                    // unimported, it never converts to a pointer (a call argument carries only its IR type).
                    if (e.Primary != nullptr && !llvm::isa<llvm::Constant>(e.Primary)
                        && !e.ConstFoldInt.has_value() && e.LiteralIdentity.empty()
                        && e.RareFields.get().CxxImportedLiteral.empty() && !e.IsCxxMacroGlobal && !e.IsCxxNullIntegerMacro)
                        return kPlainArgumentNotViable;
                    // OVBRACE2: only an integer literal 0 is one (C++11+): never a bool, nor a folded
                    // read of an imported const / constexpr object.
                    if ((sourceType != nullptr && sourceType->isIntegerTy(1))
                        || (e.RarePtrs.get().CxxFoldedConstGlobal != nullptr && !e.IsCxxMacroGlobal && !e.IsCxxNullIntegerMacro))
                        return kPlainArgumentNotViable;
                    certain = false;
                    return 2;
                }
                // OVBRACE: likewise a floating value, typed or known only by its IR type.
                if (tv.IsPrimitive() || (sourceType != nullptr && sourceType->isFloatingPointTy()))
                    return kPlainArgumentNotViable;
                certain = false;
                return 2;
            }
            if (targetMapped && !mappedTarget.Pointer && !mappedTarget.ElemPointer
                && IsCxxRecord(mappedTarget.TypeName))
            {
                if (!tv.Pointer && !tv.ElemPointer && IsCxxRecord(tv.TypeName)
                    && ResolveTypeAlias(tv.TypeName) == ResolveTypeAlias(mappedTarget.TypeName))
                    return 0;
                const std::string source = ResolveTypeAlias(CxxBraceElementIdentity(e));
                bool explicitOnly = false;
                if (!IsCxxNullTypedArgument(e) && !source.empty())
                {
                    if (FindUniqueByValueConvertingCtor(mappedTarget.TypeName, source, true, &explicitOnly))
                        return 3;
                    explicitListCtorConversionRejected |= explicitOnly;
                }
                if (!IsCxxNullTypedArgument(e) && !source.empty() && isPrimitiveBraceElement(e))
                {
                    bool ctorCertain = true;
                    if (scalarClassCtorViable(mappedTarget.TypeName, e, ctorCertain))
                    {
                        if (!ctorCertain) certain = false;
                        return 3;
                    }
                    if (ctorCertain) return kPlainArgumentNotViable;
                }
                certain = false;
                return 3;
            }
            const std::string target = primitiveOf(to);
            if (!isArithmeticName(target)) certain = false;
            auto promoted = enumPromotedTypes_.find(key);
            if (!key.empty() && !IsScopedEnumTypeName(key) && promoted != enumPromotedTypes_.end())
            {
                const std::string promotedName = primitiveOf(promoted->second);
                auto backing = enumBackingTypes.find(key);
                const std::string backingName = backing != enumBackingTypes.end()
                    ? primitiveOf(backing->second) : std::string();
                const bool narrowFixed = !backingName.empty()
                    && (backingName == "bool" || (integerBitsOf(backingName) > 0
                                                  && integerBitsOf(backingName) < 32));
                if (narrowFixed && target == backingName) return 0;
                return target == promotedName ? 1 : 2;
            }
            const std::string identity = primitiveOf(CxxBraceElementIdentity(e));
            if (identity.empty() || !isArithmeticName(identity)) certain = false;
            if (identity.empty()) return 2;
            if (identity == target) return 0;
            if (target == "int" && (identity == "bool" || (integerBitsOf(identity) > 0
                                                      && integerBitsOf(identity) < 32)))
                return 1;
            if (target == "double" && identity == "float") return 1;
            return 2;
        };
        // Per element of a class / nested list ([over.ics.list]): same class 0, into a class 3,
        // nested `{x}` into a scalar is x's rank, a class without conversion never reaches a scalar.
        auto classBraceRankOf = [&](const CxxBraceArgument& brace, const std::string& target,
                                    bool& certain) -> size_t {
            std::string element;
            std::string extent;
            if (CxxBraceContainerKindOf(target) == CxxBraceContainerKind::InitializerList)
                element = CxxBraceTargetElementSpelling(target);
            else if (!CxxArrayReferenceParameter(target, element, extent))
                element.clear();
            TypeAndValue mapped;
            if (element.empty() || !MapCTypeToTypeAndValue(element, mapped, true))
            {
                certain = false;
                return 0;
            }
            if (mapped.Pointer || mapped.ElemPointer)
            {
                size_t worst = 0;
                for (const auto& e : brace.elements)
                {
                    const TypeAndValue& tv = e.TypeAndValue;
                    if (IsCxxNullTypedArgument(e))
                    {
                        worst = std::max(worst, size_t{ 2 });
                        continue;
                    }
                    if (!tv.Pointer && !tv.ElemPointer && IsCxxRecord(tv.TypeName))
                    {
                        if (classHasNoConversion(tv.TypeName)) return kPlainArgumentNotViable;
                        certain = false;
                        worst = std::max(worst, size_t{ 3 });
                        continue;
                    }
                    if (tv.Pointer || tv.ElemPointer)
                    {
                        const CxxPointerArgumentFit fit = ClassifyCxxPointerArgument(e, element);
                        if (fit.kind == CxxPointerArgumentFit::Kind::NotViable)
                            return kPlainArgumentNotViable;
                        if (fit.kind == CxxPointerArgumentFit::Kind::Viable)
                            worst = std::max(worst, static_cast<size_t>(fit.rank));
                        else
                        {
                            certain = false;
                            worst = std::max(worst, size_t{ 2 });
                        }
                        continue;
                    }
                    if (tv.IsInteger() > 0)
                    {
                        if (auto* integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(e.Primary);
                            integer != nullptr && !integer->isZero())
                            return kPlainArgumentNotViable;
                        certain = false;
                        worst = std::max(worst, size_t{ 2 });
                        continue;
                    }
                    if (tv.IsPrimitive()) return kPlainArgumentNotViable;
                    certain = false;
                    worst = std::max(worst, size_t{ 2 });
                }
                return worst;
            }
            const bool classTarget = IsCxxRecord(mapped.TypeName);
            const bool scalarTarget = !classTarget && mapped.IsPrimitive();
            if (!classTarget && !scalarTarget)
            {
                certain = false;
                return 0;
            }
            size_t worst = 0;
            for (const auto& e : brace.elements)
            {
                const TypeAndValue& tv = e.TypeAndValue;
                const bool nested = e.IsCxxDirectConstruction && e.CxxDirectConstructionUsesBraces
                    && tv.TypeName.empty();
                const bool classElement = !nested && !tv.Pointer && !tv.ElemPointer
                    && IsCxxRecord(tv.TypeName);
                size_t rank = 2;
                if (classTarget)
                {
                    if (classElement && ResolveTypeAlias(tv.TypeName)
                        == ResolveTypeAlias(mapped.TypeName))
                        rank = 0;
                    else if (nested)
                    {
                        rank = 3;
                        certain = false;
                    }
                    else
                    {
                        const std::string source = ResolveTypeAlias(CxxBraceElementIdentity(e));
                        bool explicitOnly = false;
                        if (!IsCxxNullTypedArgument(e) && !source.empty()
                            && FindUniqueByValueConvertingCtor(mapped.TypeName, source, true, &explicitOnly))
                            rank = 3;
                        else if (!classElement && isPrimitiveBraceElement(e))
                        {
                            explicitListCtorConversionRejected |= explicitOnly;
                            bool ctorCertain = true;
                            if (scalarClassCtorViable(mapped.TypeName, e, ctorCertain))
                            {
                                if (!ctorCertain) certain = false;
                                rank = 3;
                            }
                            else if (ctorCertain) rank = kPlainArgumentNotViable;
                            else
                            {
                                rank = 3;
                                certain = false;
                            }
                        }
                        else
                        {
                            rank = 3;
                            certain = false;
                        }
                    }
                    if (rank == kPlainArgumentNotViable) return rank;
                }
                else if (nested)
                {
                    const auto& inner = e.RareFields.get().CxxDirectConstructionArguments;
                    if (inner.empty()) rank = 0;
                    else if (inner.size() == 1) rank = elementRank(inner.front(), element, certain);
                    else rank = kPlainArgumentNotViable;
                }
                else if (classElement)
                {
                    if (classHasNoConversion(tv.TypeName)) rank = kPlainArgumentNotViable;
                    else { rank = 3; certain = false; }
                }
                else rank = elementRank(e, element, certain);
                worst = std::max(worst, rank);
            }
            return worst;
        };
        // Candidates tied on priority and arity: clang ranks a braced list by its WORST element
        // conversion ([over.ics.list]); the candidate whose worst element ranks lowest wins. A tie
        // between two candidates that the model classifies exactly is ambiguous in clang, so the
        // caller refuses it (the old first-declared pick silently chose one). `certain` is false when
        // the rank is not decidable here: several braced arguments (per-argument dominance), or an
        // element/parameter spelling outside the arithmetic model.
        // CVAMB: one braced argument against a candidate's parameter: its worst element (clang ranks a
        // list by its worst element conversion, [over.ics.list]). Unmodelled spellings are uncertain.
        auto braceRankOf = [&](const CxxBraceArgument& brace, const std::vector<std::string>& params,
                               bool& certain) -> size_t {
            if (brace.parameterIndex >= params.size())
            {
                certain = false;
                return 0;
            }
            if (brace.hasCxxClassElements)
                return classBraceRankOf(brace, params[brace.parameterIndex], certain);
            const std::string& target = params[brace.parameterIndex];
            std::string element;
            std::string extent;
            if (CxxBraceContainerKindOf(target) == CxxBraceContainerKind::InitializerList)
                element = CxxBraceTargetElementSpelling(target);
            else if (!CxxArrayReferenceParameter(target, element, extent))
            {
                // OVBRACE2: an aggregate is not viable when an element cannot reach its pointer field
                // ([over.ics.list]); its rank otherwise stays unmodelled.
                if (!brace.hasNestedBraceElements && !CxxBraceParameterIsPointer(target))
                    for (size_t k = 0; k < brace.elements.size(); ++k)
                    {
                        std::string field;
                        TypeAndValue mappedField;
                        bool fieldCertain = true;
                        if (!CxxAggregateFieldCtype(StripCxxRefAndCv(target), k, field)
                            || CxxBraceFieldIsReference(field))
                            break;
                        if (MapCTypeToTypeAndValue(field, mappedField, true)
                            && (mappedField.Pointer || mappedField.ElemPointer)
                            && elementRank(brace.elements[k], field, fieldCertain) == kPlainArgumentNotViable)
                            return kPlainArgumentNotViable;
                    }
                certain = false;
                return 0;
            }
            if (element.empty())
            {
                certain = false;
                return 0;
            }
            size_t worst = 0;
            for (const auto& e : brace.elements)
                worst = std::max(worst, elementRank(e, element, certain));
            return worst;
        };
        // CVAMB: per-argument ranks from argument index `first` on ([over.best.ics]): a braced slot by its
        // worst element, a plain scalar by identity or promotion. Other plain arguments are uncertain.
        bool unranked = false;   // set per candidate by argumentRanks
        // DIRECTBR: per plain argument, an identity reference binding: 0 `T&` / `T&&`, 1 `const T&`, -1 none.
        std::vector<int> referenceBindings;
        auto argumentRanks = [&](const std::vector<std::string>& params, bool& certain, size_t first) {
            unranked = false;
            referenceBindings.clear();
            std::vector<size_t> ranks;
            for (size_t k = first; k < arguments.size() && k < params.size(); ++k)
            {
                referenceBindings.resize(k - first + 1, -1);
                const CxxBraceArgument* braced = nullptr;
                for (const auto& brace : braceArguments)
                    if (brace.parameterIndex == k) braced = &brace;
                if (braced != nullptr)
                {
                    ranks.push_back(braceRankOf(*braced, params, certain));
                    continue;
                }
                // CVAMB r1: a reference parameter's binding and cv are not modelled. A non-const lvalue
                // reference binds only an lvalue of its own referent (anything else is not viable); every
                // other reference binding is uncertain, so a tie on it is never refused.
                const std::string& spelling = params[k];
                const CxxPointerArgumentFit pointerFit = ClassifyCxxPointerArgument(arguments[k], spelling);
                if (pointerFit.kind != CxxPointerArgumentFit::Kind::NotApplicable)
                {
                    // The function-pointer and object-pointer ranks tie among themselves on cv only.
                    if (pointerFit.kind != CxxPointerArgumentFit::Kind::Viable || !pointerFit.boolConversion)
                        certain = false;
                    unranked |= pointerFit.kind == CxxPointerArgumentFit::Kind::Unranked;
                    ranks.push_back(pointerFit.kind == CxxPointerArgumentFit::Kind::NotViable
                        ? kPlainArgumentNotViable : pointerFit.rank);
                    continue;
                }
                TypeAndValue mappedParameter;
                bool mappedReference = MapCTypeToTypeAndValue(spelling, mappedParameter, true);
                if (mappedReference) MarkCxxReferenceField(spelling, mappedParameter, true);
                if (mappedReference && (mappedParameter.IsAlias || mappedParameter.IsRvalueRef))
                {
                    const bool rvalueRef = mappedParameter.IsRvalueRef;
                    const bool constRef = mappedParameter.CxxConstRef();
                    const bool lvalueArg = !arguments[k].IsRvalue && arguments[k].CxxLvalueKind != 0
                        && arguments[k].CxxLvalueKind != 3
                        && !IsCxxEnumeratorPrvalueStorage(arguments[k].Storage);
                    bool referentCertain = true;
                    // DIRECTBR: a scalar or class referent ranks as itself (the reference maps to a pointer).
                    const bool plainReferent = !mappedParameter.IsCxxRefToPointer
                        && spelling.find('*') == std::string::npos && spelling.find('(') == std::string::npos;
                    const size_t referentRank = elementRank(arguments[k],
                        plainReferent ? StripCxxRefAndCv(spelling) : spelling, referentCertain);
                    const TypeAndValue& source = arguments[k].TypeAndValue;
                    const bool identity = plainReferent && referentCertain && referentRank == 0;
                    const bool constSource = identity && !source.Pointer && !source.ElemPointer
                        && (source.IsConstObject() || (IsCxxRecord(source.TypeName)
                            ? CxxConstReceiverKind(arguments[k]) != 0 : IsCxxConstScalarSource(arguments[k])));
                    certain = false;
                    // CVTIE: `const T *&` does not bind an lvalue `T *` (a qualification conversion needs a temporary).
                    const bool pointeeConstMismatch = !constRef && !rvalueRef && mappedParameter.IsCxxRefToPointer
                        && arguments[k].TypeAndValue.Pointer
                        && (CxxSpellingPointeeConstMask(spelling, 1) & 1u) != 0
                        && arguments[k].TypeAndValue.PointeeConstMask() == 0;
                    if ((!constRef && !rvalueRef && (!lvalueArg || constSource
                                                     || (referentCertain && referentRank != 0)))
                        || (rvalueRef && (lvalueArg || constSource)) || pointeeConstMismatch)
                        ranks.push_back(kPlainArgumentNotViable);
                    else
                    {
                        ranks.push_back(referentCertain ? referentRank : 0);
                        if (identity) referenceBindings.back() = constRef ? 1 : 0;
                    }
                    continue;
                }
                // Everything else ranks by identity or promotion (pointer arguments were judged above).
                bool argumentCertain = true;
                size_t rank = elementRank(arguments[k], params[k], argumentCertain);
                if (!argumentCertain)
                {
                    certain = false;
                    rank = 0;
                }
                ranks.push_back(rank);
            }
            return ranks;
        };
        // [over.match.best]: -1 when `a` is better (no worse anywhere, better somewhere), 1 when `b` is,
        // 0 when equal, 2 when each is better somewhere (no best candidate: clang reports ambiguous).
        auto compareRanks = [](const std::vector<size_t>& a, const std::vector<size_t>& b) {
            bool aBetter = false;
            bool bBetter = false;
            for (size_t i = 0; i < a.size() && i < b.size(); ++i)
            {
                aBetter |= a[i] < b[i];
                bBetter |= b[i] < a[i];
            }
            if (aBetter && bBetter) return 2;
            return aBetter ? -1 : (bBetter ? 1 : 0);
        };
        // DIRECTBR [over.ics.rank] 3.2.3 / 3.2.6: on an otherwise equal pair, `T&&` (rvalue) or `T&`
        // (mutable lvalue) binds better than `const T&`; -1 when `a` is better, 1 when `b` is, else 0.
        auto compareReferenceBindings = [](const std::vector<int>& a, const std::vector<int>& b) {
            bool aBetter = false;
            bool bBetter = false;
            for (size_t i = 0; i < a.size() && i < b.size(); ++i)
            {
                if (a[i] < 0 || b[i] < 0) continue;
                aBetter |= a[i] < b[i];
                bBetter |= b[i] < a[i];
            }
            return aBetter == bBetter ? 0 : (aBetter ? -1 : 1);
        };
        // Display of one candidate for the ambiguity refusal: name(params), C++ types shown as CFlat.
        auto displayCandidate = [&](const std::string& name, const std::vector<std::string>& params) {
            std::string shown = name + "(";
            for (size_t p = 0; p < params.size(); ++p)
            {
                // CVTIE: the CFlat spelling of a C++ scope (std.initializer_list<int>).
                std::string one = DisplayCxxClassName(params[p]);
                for (size_t at; (at = one.find("::")) != std::string::npos;) one.replace(at, 2, ".");
                shown += (p == 0 ? "" : ", ") + one;
            }
            return shown + ")";
        };
        // CVTIE: a candidate seen by the scan; the running best is compared to one rival at a time, so
        // the pick is checked against every viable candidate afterwards ([over.match.best]).
        struct SeenBraceCandidate
        {
            int priority = 0;
            std::vector<size_t> ranks;
            bool certain = false;
            std::vector<std::string> shownParams;
            bool isTemplate = false;
            bool unranked = false;   // holds a function pointer that may not fit (see ClassifyCxxPointerArgument)
        };
        auto isNotViable = [&](const std::vector<size_t>& ranks) {
            return std::find(ranks.begin(), ranks.end(), kPlainArgumentNotViable) != ranks.end();
        };
        auto noteRivalsOfPick = [&](const std::vector<SeenBraceCandidate>& seen, int priority,
                                    const std::vector<size_t>& pickRanks, bool pickCertain,
                                    bool pickIsTemplate,
                                    const std::vector<std::string>& pickParams, const std::string& name,
                                    bool& tied, std::vector<std::string>& tiedList) {
            bool pickUnranked = false;
            for (const auto& entry : seen)
                pickUnranked |= entry.priority == priority && entry.shownParams == pickParams && entry.unranked;
            for (const auto& rival : seen)
            {
                if (rival.priority != priority || rival.shownParams == pickParams
                    || (!pickUnranked && !rival.unranked) || isNotViable(rival.ranks))
                    continue;
                tied = true;
                std::string shown = displayCandidate(name, rival.shownParams);
                if (std::find(tiedList.begin(), tiedList.end(), shown) == tiedList.end())
                    tiedList.push_back(std::move(shown));
            }
            if (!pickCertain) return;
            for (const auto& rival : seen)
            {
                if (rival.priority != priority || !rival.certain || rival.shownParams == pickParams
                    || compareRanks(pickRanks, rival.ranks) == -1
                    || (rival.isTemplate && compareRanks(pickRanks, rival.ranks) == 0))
                    continue;
                tied = true;
                std::string shown = displayCandidate(name, rival.shownParams);
                if (std::find(tiedList.begin(), tiedList.end(), shown) == tiedList.end())
                    tiedList.push_back(std::move(shown));
            }
        };
        struct FreeCandidate
        {
            std::vector<std::string> paramTypes;
            std::string retType;
            std::vector<std::string> paramNames;
            std::vector<std::string> templatePatternTypes;
            std::string file;
            int line = 1;
            int col = 0;
            bool isNoexcept = false;
            bool isTemplate = false;
            bool hasConstListPattern = false;
        };
        enum class BraceTemplateDeduction { Deduced, NoMatch, Unsupported };
        auto deduceBraceTemplate = [&](const cflat_cinterop::RawFunctionTemplate& functionTemplate,
                                       std::vector<std::string>& parameterTypes,
                                       std::vector<std::string>& templatePatternTypes) {
            if (arguments.size() < functionTemplate.minArity
                || arguments.size() > functionTemplate.maxArity)
                return BraceTemplateDeduction::NoMatch;
            if (functionTemplate.typeParameterCount == 0 || functionTemplate.hasParameterPack)
                return BraceTemplateDeduction::Unsupported;
            const std::vector<std::string>& typeParameters = functionTemplate.typeParameterNames;
            if (typeParameters.size() != functionTemplate.typeParameterCount
                || std::any_of(typeParameters.begin(), typeParameters.end(),
                               [](const std::string& name) { return name.empty(); }))
                return BraceTemplateDeduction::Unsupported;

            auto matchingToken = [](const std::string& spelling, const std::string& wanted) {
                for (size_t at = 0; at < spelling.size(); )
                {
                    if (!std::isalpha((unsigned char)spelling[at]) && spelling[at] != '_')
                    { ++at; continue; }
                    const size_t begin = at++;
                    while (at < spelling.size()
                           && (std::isalnum((unsigned char)spelling[at]) || spelling[at] == '_'))
                        ++at;
                    if (spelling.compare(begin, at - begin, wanted) == 0) return true;
                }
                return false;
            };
            auto simpleTypeParameter = [&](std::string spelling) {
                spelling = TrimCxxBraceType(spelling);
                while (spelling.starts_with("const ") || spelling.starts_with("volatile "))
                    spelling.erase(0, spelling.find(' ') + 1);
                for (const std::string& parameter : typeParameters)
                    if (spelling == parameter) return parameter;
                return std::string();
            };
            std::map<std::string, std::string> deduced;
            auto addDeduction = [&](const std::string& parameter, const std::string& identity) {
                std::string spelling;
                if (identity.empty() || !CxxSpellingForCflatType(identity, spelling))
                    return BraceTemplateDeduction::Unsupported;
                auto [it, inserted] = deduced.emplace(parameter, spelling);
                return inserted || SqueezeCxxSpelling(it->second) == SqueezeCxxSpelling(spelling)
                    ? BraceTemplateDeduction::Deduced : BraceTemplateDeduction::NoMatch;
            };
            for (size_t index = 0; index < functionTemplate.parameterTypes.size()
                                  && index < arguments.size(); ++index)
            {
                const std::string& pattern = functionTemplate.parameterTypes[index];
                std::vector<std::string> occurringParameters;
                for (const std::string& parameter : typeParameters)
                    if (matchingToken(pattern, parameter)) occurringParameters.push_back(parameter);
                if (occurringParameters.empty()) continue;

                const CxxBraceArgument* brace = nullptr;
                for (const auto& candidateBrace : braceArguments)
                    if (candidateBrace.parameterIndex == index)
                    { brace = &candidateBrace; break; }
                if (brace != nullptr)
                {
                    if (CxxBraceContainerKindOf(pattern) != CxxBraceContainerKind::InitializerList
                        || brace->hasCxxClassElements)
                        return BraceTemplateDeduction::Unsupported;
                    const std::string elementParameter = simpleTypeParameter(
                        CxxBraceTargetElementSpelling(pattern));
                    if (elementParameter.empty()
                        || std::find(occurringParameters.begin(), occurringParameters.end(),
                                     elementParameter) == occurringParameters.end())
                        return BraceTemplateDeduction::Unsupported;
                    // An empty list is a non-deduced context ([temp.deduct.call]/1), not a failure.
                    if (brace->elements.empty()) continue;
                    if (brace->hasMixedElements) return BraceTemplateDeduction::NoMatch;
                    const std::string identity = CxxBraceElementIdentity(brace->elements.front());
                    for (const auto& element : brace->elements)
                        if (CxxBraceElementIdentity(element) != identity)
                            return BraceTemplateDeduction::NoMatch;
                    const BraceTemplateDeduction result = addDeduction(elementParameter, identity);
                    if (result != BraceTemplateDeduction::Deduced) return result;
                    continue;
                }

                const std::string valueParameter = simpleTypeParameter(pattern);
                if (valueParameter.empty()
                    || std::find(occurringParameters.begin(), occurringParameters.end(), valueParameter)
                        == occurringParameters.end())
                    return BraceTemplateDeduction::Unsupported;
                const BraceTemplateDeduction result = addDeduction(
                    valueParameter, CxxBraceElementIdentity(arguments[index]));
                if (result != BraceTemplateDeduction::Deduced) return result;
            }
            if (deduced.size() != typeParameters.size()) return BraceTemplateDeduction::NoMatch;

            auto substitute = [&](const std::string& pattern) {
                std::string result;
                for (size_t at = 0; at < pattern.size(); )
                {
                    if (!std::isalpha((unsigned char)pattern[at]) && pattern[at] != '_')
                    { result += pattern[at++]; continue; }
                    const size_t begin = at++;
                    while (at < pattern.size()
                           && (std::isalnum((unsigned char)pattern[at]) || pattern[at] == '_'))
                        ++at;
                    const std::string token = pattern.substr(begin, at - begin);
                    auto found = deduced.find(token);
                    result += found == deduced.end() ? token : found->second;
                }
                return result;
            };
            parameterTypes.clear();
            for (const std::string& parameter : functionTemplate.parameterTypes)
                parameterTypes.push_back(substitute(parameter));
            templatePatternTypes = functionTemplate.parameterTypes;
            return BraceTemplateDeduction::Deduced;
        };
        if (ownerType.empty())
        {
            auto it = cxxFunctionSignatures_.find(functionName);
            auto templateIt = cxxFunctionTemplates_.find(functionName);
            if (it == cxxFunctionSignatures_.end() && templateIt == cxxFunctionTemplates_.end())
                return false;
            const bool hasNonTemplateSignature = it != cxxFunctionSignatures_.end()
                && std::any_of(it->second.begin(), it->second.end(), [](const auto& signature) {
                    return !signature.linkageName.starts_with("__cflat_tpl_");
                });
            const bool hasTemplateOverloadSet = templateIt != cxxFunctionTemplates_.end()
                && templateIt->second.size() > 1;
            if (!hasNonTemplateSignature && !hasTemplateOverloadSet) return false;
            std::vector<FreeCandidate> candidates;
            if (it != cxxFunctionSignatures_.end())
                for (const auto& sig : it->second)
                {
                    // A brace wrapper registered by an earlier call is not a C++ overload: its
                    // backed-list `const E *` parameter would take a later list in the wrong slot.
                    if (sig.linkageName.starts_with("__cflat_tpl_")) continue;
                    FreeCandidate candidate;
                    candidate.paramTypes = sig.paramSpellings;
                    candidate.retType = sig.retSpelling;
                    candidate.paramNames = sig.paramNames;
                    candidate.file = sig.file;
                    candidate.line = sig.line;
                    candidate.col = sig.col;
                    candidate.isNoexcept = sig.isNoexcept;
                    candidates.push_back(std::move(candidate));
                }
            if (templateIt != cxxFunctionTemplates_.end())
                for (const auto& functionTemplate : templateIt->second)
                {
                    if (functionTemplate.kind != cflat_cinterop::RawFunctionTemplate::Free) continue;
                    std::vector<std::string> parameterTypes;
                    std::vector<std::string> patternTypes;
                    const BraceTemplateDeduction deduction = deduceBraceTemplate(
                        functionTemplate, parameterTypes, patternTypes);
                    if (deduction == BraceTemplateDeduction::Unsupported) return false;
                    if (deduction == BraceTemplateDeduction::NoMatch) continue;
                    FreeCandidate candidate;
                    candidate.paramTypes = std::move(parameterTypes);
                    candidate.paramNames = functionTemplate.parameterNames;
                    candidate.templatePatternTypes = std::move(patternTypes);
                    candidate.file = functionTemplate.file;
                    candidate.line = functionTemplate.line;
                    candidate.col = functionTemplate.col;
                    candidate.isNoexcept = functionTemplate.isNoexcept;
                    candidate.isTemplate = true;
                    candidate.hasConstListPattern = std::any_of(
                        functionTemplate.parameterTypes.begin(), functionTemplate.parameterTypes.end(),
                        [](const std::string& parameter) {
                            return parameter.find("initializer_list<const ") != std::string::npos;
                        });
                    candidates.push_back(std::move(candidate));
                }
            int selectedBracePriority = 100;
            std::vector<size_t> selectedRanks;
            std::vector<int> selectedReferenceBindings;
            size_t selectedExtraParameters = static_cast<size_t>(-1);
            bool selectedCertain = false;
            bool bracesTied = false;
            std::vector<std::string> tiedCandidates;
            std::vector<SeenBraceCandidate> seenCandidates;
            std::vector<std::string> selectedShownParams;
            // CVTIE: a known non-viable candidate leaves the set; pass 1 keeps clang's refusal when none is viable.
            for (int pass = 0; pass < 2 && !selected.found; ++pass)
            for (const auto& sig : candidates)
            {
                if (sig.paramTypes.size() < arguments.size()
                    || !fitsBraces(sig.paramTypes)
                    || !nonBraceArgumentsFit(sig.paramTypes, false)) continue;
                const auto bracePriority = bracePriorityFor(
                    sig.paramTypes, sig.paramNames, candidates.size() > 1);
                if (!bracePriority) continue;
                // CVAMB: defaulted parameters are not ranked (clang ties a default-argument overload on its
                // arguments alone); braced and plain arguments rank per argument.
                bool certain = true;
                const std::vector<size_t> ranks = argumentRanks(sig.paramTypes, certain, 0);
                if (pass == 0 && isNotViable(ranks)) continue;
                seenCandidates.push_back({ *bracePriority, ranks, certain, sig.paramTypes,
                                           sig.isTemplate, unranked });
                const size_t extraParameters = sig.paramTypes.size() - arguments.size();
                int order = selected.found ? compareRanks(ranks, selectedRanks) : -1;
                if (selected.found && order == 0)
                    order = compareReferenceBindings(referenceBindings, selectedReferenceBindings);
                // CVAMB r1: an uncertain tie keeps master's fewer-defaulted-parameters preference.
                if (selected.found && order == 0 && !(certain && selectedCertain))
                    order = extraParameters < selectedExtraParameters ? -1
                        : (extraParameters > selectedExtraParameters ? 1 : 0);
                if (selected.found && order == 0 && certain && selectedCertain
                    && sig.isTemplate != selected.isTemplate)
                    order = sig.isTemplate ? 1 : -1;
                if (selected.found && order == 0 && certain && selectedCertain
                    && sig.isTemplate && selected.isTemplate)
                {
                    auto normalizedConstList = [](std::vector<std::string> patterns, bool& hadConst) {
                        for (std::string& pattern : patterns)
                            for (size_t at; (at = pattern.find("initializer_list<const "))
                                                 != std::string::npos; )
                            {
                                hadConst = true;
                                pattern.replace(at, std::string("initializer_list<const ").size(),
                                                "initializer_list<");
                            }
                        return patterns;
                    };
                    bool candidateConst = false;
                    bool selectedConst = false;
                    const auto candidatePattern = normalizedConstList(sig.templatePatternTypes,
                                                                       candidateConst);
                    const auto selectedPattern = normalizedConstList(
                        selected.templatePatternTypes, selectedConst);
                    if (candidatePattern == selectedPattern && candidateConst != selectedConst)
                        order = candidateConst ? -1 : 1;
                }
                const bool deferTemplateTie = selected.found && order == 0 && certain && selectedCertain
                    && sig.isTemplate && selected.isTemplate;
                const bool better = !selected.found
                    || *bracePriority < selectedBracePriority
                    || (*bracePriority == selectedBracePriority && order == -1);
                if (!better)
                {
                    if (selected.found && *bracePriority == selectedBracePriority && order != 1
                        && !deferTemplateTie)
                    {
                        if (certain && selectedCertain) bracesTied = true;
                        else bracesTied = selectedCertain = false;
                        if (bracesTied) tiedCandidates.push_back(displayCandidate(functionName, sig.paramTypes));
                    }
                    continue;
                }
                // A strictly better candidate replaces any earlier tie.
                bracesTied = false;
                tiedCandidates.clear();
                selected.paramTypes = sig.paramTypes;
                selected.paramNames = sig.paramNames;
                selected.retType = sig.retType;
                selected.target = CxxNameFromCflat(functionName);
                selected.templatePatternTypes = sig.templatePatternTypes;
                selected.file = sig.file;
                selected.line = sig.line;
                selected.col = sig.col;
                selected.isNoexcept = sig.isNoexcept;
                selected.isTemplate = sig.isTemplate;
                selected.hasConstListPattern = sig.hasConstListPattern;
                selectedBracePriority = *bracePriority;
                selectedRanks = ranks;
                selectedReferenceBindings = referenceBindings;
                selectedExtraParameters = extraParameters;
                selectedCertain = certain;
                selected.found = true;
                selectedShownParams = sig.paramTypes;
                tiedCandidates = {displayCandidate(functionName, sig.paramTypes)};
            }
            // An explicit-only element converts to nothing here: a non-viable pick leaves the set, so no
            // tie is diagnosed and the call takes the no-match path (clang: no matching function).
            if (selected.found && explicitListCtorConversionRejected && isNotViable(selectedRanks))
            {
                selected.found = false;
                bracesTied = false;
                tiedCandidates.clear();
                if (initializerListRefusal.empty())
                    initializerListRefusal = std::format(
                        "no overload of '{}' matches the given arguments.", functionName);
            }
            if (selected.found)
                noteRivalsOfPick(seenCandidates, selectedBracePriority, selectedRanks, selectedCertain,
                                 selected.isTemplate,
                                 selectedShownParams, functionName, bracesTied, tiedCandidates);
            if (bracesTied)
            {
                std::string candidateList;
                for (const auto& c : tiedCandidates)
                    candidateList += (candidateList.empty() ? "" : ", ") + c;
                error = std::format("ambiguous call to '{}': no candidate ranks better than the others: "
                                    "{}. Cast the argument to the parameter type you mean.",
                                    functionName, candidateList);
                return false;
            }
            if (!selected.found)
            {
                if (!initializerListRefusal.empty()) error = initializerListRefusal;
                else if (hasMixedBraceElements)
                    error = "brace arguments must contain scalar values of one type";
                return false;
            }
        }
        else
        {
            auto record = cxxRecordEntries_.find(ownerType);
            if (record == cxxRecordEntries_.end()) return false;
            /*
             * DIAGARG: a member the owner does not declare is found in its public bases ([class.member.lookup]:
             * the nearest declaring class hides the rest); two distinct declaring classes keep the other routes.
             */
            auto declaresMember = [&](const CRecordEntry& entry) {
                return std::any_of(entry.members.begin(), entry.members.end(),
                    [&](const auto& member) { return member.name == memberName; });
            };
            if (!declaresMember(record->second))
            {
                const std::string missError = !initializerListRefusal.empty() ? initializerListRefusal
                    : hasMixedBraceElements ? std::string("brace arguments must contain scalar values of one type")
                    : std::string();
                std::set<std::string> declaring;
                std::set<std::string> seen;
                std::function<void(const CRecordEntry&)> visitBases;
                visitBases = [&](const CRecordEntry& entry) {
                    const auto bases = entry.bases;
                    for (const auto& base : bases)
                    {
                        if (base.access != cflat_cinterop::AccessPublic) continue;
                        const std::string baseName = ResolveCxxBaseIdentity(base);
                        if (baseName.empty() || !seen.insert(baseName).second) continue;
                        EnsureCxxRecordProjected(baseName, false);
                        auto baseRecord = cxxRecordEntries_.find(baseName);
                        if (baseRecord == cxxRecordEntries_.end()) continue;
                        if (declaresMember(baseRecord->second)) declaring.insert(baseName);
                        else visitBases(baseRecord->second);
                    }
                };
                visitBases(record->second);
                record = declaring.size() == 1 ? cxxRecordEntries_.find(*declaring.begin())
                                               : cxxRecordEntries_.end();
                if (record == cxxRecordEntries_.end() || !inheritedLookup)
                {
                    if (inheritedSkipped != nullptr) *inheritedSkipped = record != cxxRecordEntries_.end();
                    error = missError;
                    return false;
                }
                inheritedMiss.emplace(arguments, braceArguments);
                inheritedMissError = missError;
            }
            const bool hasOverloadSet = std::count_if(
                record->second.members.begin(), record->second.members.end(), [&](const auto& member) {
                    return member.name == memberName
                        && (member.kind == cflat_cinterop::RawCxxMember::Instance
                            || member.kind == cflat_cinterop::RawCxxMember::StaticMethod);
                }) > 1;
            const auto pinnedMembers = record->second.members; // `fallback` points into it after the loop
            const cflat_cinterop::RawCxxMember* fallback = nullptr;
            int fallbackBracePriority = 100;
            std::vector<size_t> fallbackRanks;
            std::vector<int> fallbackReferenceBindings;
            size_t fallbackExtraParameters = static_cast<size_t>(-1);
            bool fallbackCertain = false;
            // CVAMB: the receiver's cv (bit 1 const, bit 2 volatile) and whether it is an lvalue. An
            // rvalue receiver or a viability question is left uncertain rather than ranked here.
            const bool receiverLvalue = !arguments.empty() && !arguments.front().IsRvalue
                && arguments.front().CxxLvalueKind != 0 && arguments.front().CxxLvalueKind != 3;
            const int receiverCv = arguments.empty() ? 0 : CxxReceiverCv(arguments.front());
            // Cv bits a viable implicit object adds to the receiver ([over.ics.rank] 3.2.6): fewer is
            // better; `&` and no ref-qualifier bind alike. Non-viable or rvalue cases are uncertain.
            auto receiverAddedCv = [&](const cflat_cinterop::RawCxxMember& m, bool& known) -> size_t {
                const int memberCv = (m.isConst ? 1 : 0) | (m.isVolatile ? 2 : 0);
                if (!receiverLvalue || m.refQualifier == cflat_cinterop::CxxRefQualifierRValue
                    || (memberCv & receiverCv) != receiverCv)
                {
                    known = false;
                    return 0;
                }
                const int added = memberCv ^ receiverCv;
                return static_cast<size_t>((added & 1) + ((added >> 1) & 1));
            };
            // An instance member lists its implicit object parameter first; the display omits it.
            auto memberShownParams = [](const cflat_cinterop::RawCxxMember& member) {
                const size_t skip = member.kind == cflat_cinterop::RawCxxMember::Instance
                    && !member.paramTypes.empty() ? 1 : 0;
                return std::vector<std::string>(member.paramTypes.begin() + skip, member.paramTypes.end());
            };
            bool bracesTied = false;
            std::vector<std::string> tiedCandidates;
            std::vector<SeenBraceCandidate> seenCandidates;
            std::vector<std::string> fallbackShownParams;
            // CVTIE: as in the free scan, pass 1 runs only when no candidate is viable.
            for (int pass = 0; pass < 2 && fallback == nullptr; ++pass)
            for (const auto& member : pinnedMembers)
            {
                if (member.name != memberName
                    || (member.kind != cflat_cinterop::RawCxxMember::Instance
                        && member.kind != cflat_cinterop::RawCxxMember::StaticMethod))
                    continue;
                const bool instance = member.kind == cflat_cinterop::RawCxxMember::Instance;
                if (member.paramTypes.size() < arguments.size()
                    || !fitsBraces(member.paramTypes)
                    || !nonBraceArgumentsFit(member.paramTypes, member.kind == cflat_cinterop::RawCxxMember::Instance)) continue;
                const bool receiverLooksPresent = !arguments.empty()
                    && arguments.front().TypeAndValue.TypeName == ownerType;
                if (instance != receiverLooksPresent) continue;
                const auto bracePriority = bracePriorityFor(
                    member.paramTypes, member.paramNames, hasOverloadSet);
                if (!bracePriority) continue;
                // CVAMB: the receiver ranks first ([over.ics.rank] 3.2.6, see receiverAddedCv), then the arguments.
                bool certain = true;
                bool receiverKnown = true;
                std::vector<size_t> ranks;
                if (instance) ranks.push_back(receiverAddedCv(member, receiverKnown));
                if (!receiverKnown) certain = false;
                const std::vector<size_t> argumentRanksOf = argumentRanks(member.paramTypes, certain,
                                                                          instance ? 1 : 0);
                ranks.insert(ranks.end(), argumentRanksOf.begin(), argumentRanksOf.end());
                if (pass == 0 && isNotViable(ranks)) continue;
                seenCandidates.push_back({ *bracePriority, ranks, certain,
                                           memberShownParams(member), false, unranked });
                const size_t extraParameters = member.paramTypes.size() - arguments.size();
                int order = fallback != nullptr ? compareRanks(ranks, fallbackRanks) : -1;
                if (fallback != nullptr && order == 0)
                    order = compareReferenceBindings(referenceBindings, fallbackReferenceBindings);
                // CVAMB r1: an uncertain tie keeps master's fewer-defaulted-parameters preference.
                if (fallback != nullptr && order == 0 && !(certain && fallbackCertain))
                    order = extraParameters < fallbackExtraParameters ? -1
                        : (extraParameters > fallbackExtraParameters ? 1 : 0);
                const bool better = fallback == nullptr
                    || *bracePriority < fallbackBracePriority
                    || (*bracePriority == fallbackBracePriority && order == -1);
                if (!better)
                {
                    if (*bracePriority == fallbackBracePriority && order != 1)
                    {
                        if (certain && fallbackCertain) bracesTied = true;
                        else bracesTied = fallbackCertain = false;
                        if (bracesTied)
                            tiedCandidates.push_back(displayCandidate(memberName, memberShownParams(member)));
                    }
                    continue;
                }
                bracesTied = false;
                tiedCandidates = {displayCandidate(memberName, memberShownParams(member))};
                fallbackShownParams = memberShownParams(member);
                fallback = &member;
                fallbackBracePriority = *bracePriority;
                fallbackRanks = ranks;
                fallbackReferenceBindings = referenceBindings;
                fallbackExtraParameters = extraParameters;
                fallbackCertain = certain;
            }
            // Same as the free-function path: a non-viable explicit-only pick leaves the set.
            if (fallback != nullptr && explicitListCtorConversionRejected && isNotViable(fallbackRanks))
            {
                fallback = nullptr;
                bracesTied = false;
                tiedCandidates.clear();
            }
            if (fallback != nullptr)
                noteRivalsOfPick(seenCandidates, fallbackBracePriority, fallbackRanks, fallbackCertain,
                                 false,
                                 fallbackShownParams, memberName, bracesTied, tiedCandidates);
            if (bracesTied)
            {
                std::string candidateList;
                for (const auto& c : tiedCandidates)
                    candidateList += (candidateList.empty() ? "" : ", ") + c;
                error = std::format("ambiguous call to '{}': no candidate ranks better than the others: "
                                    "{}. Cast the argument to the parameter type you mean.",
                                    memberName, candidateList);
                return false;
            }
            if (fallback == nullptr)
            {
                if (!initializerListRefusal.empty()) error = initializerListRefusal;
                else if (hasMixedBraceElements)
                    error = "brace arguments must contain scalar values of one type";
                return false;
            }
            selected.paramTypes = fallback->paramTypes;
            selected.paramNames = fallback->paramNames;
            selected.retType = fallback->retType;
            selected.file = fallback->file;
            selected.line = fallback->line;
            selected.col = fallback->col;
            selected.isNoexcept = fallback->isNoexcept;
            selected.instance = fallback->kind == cflat_cinterop::RawCxxMember::Instance;
            selected.isConst = fallback->isConst;
            selected.found = true;
        }

        // A nested-brace list ranked onto a SCALAR element (`g({{1}, {2}})` -> initializer_list<int>)
        // is a scalar list: each `{x}` is x and `{}` the zero value ([over.ics.list], [dcl.init.list]).
        for (auto& brace : braceArguments)
        {
            if (!brace.hasNestedBraceElements || brace.parameterIndex >= selected.paramTypes.size())
                continue;
            const std::string& target = selected.paramTypes[brace.parameterIndex];
            std::string element;
            std::string extent;
            if (CxxBraceContainerKindOf(target) == CxxBraceContainerKind::InitializerList)
                element = CxxBraceTargetElementSpelling(target);
            else if (!CxxArrayReferenceParameter(target, element, extent))
                continue;
            TypeAndValue mapped;
            if (element.empty() || !MapCTypeToTypeAndValue(element, mapped, true) || mapped.Pointer
                || mapped.ElemPointer || !mapped.IsPrimitive() || IsCxxRecord(mapped.TypeName))
                continue;
            llvm::Type* scalarTy = GetType(mapped);
            if (scalarTy == nullptr || (!scalarTy->isIntegerTy() && !scalarTy->isFloatingPointTy()))
                continue;
            bool flat = true;
            for (const auto& e : brace.elements)
                flat = flat && e.IsCxxDirectConstruction && e.CxxDirectConstructionUsesBraces
                    && e.TypeAndValue.TypeName.empty() && e.RareFields.get().CxxDirectConstructionArguments.size() <= 1;
            if (!flat) continue;
            std::vector<NamedVariable> scalars;
            for (const auto& e : brace.elements)
            {
                if (!e.RareFields.get().CxxDirectConstructionArguments.empty())
                {
                    scalars.push_back(e.RareFields.get().CxxDirectConstructionArguments.front());
                    continue;
                }
                NamedVariable zero;
                zero.TypeAndValue = mapped;
                zero.Primary = llvm::Constant::getNullValue(scalarTy);
                zero.BaseType = scalarTy;
                zero.IsRvalue = true;
                scalars.push_back(std::move(zero));
            }
            brace.elements = std::move(scalars);
            brace.hasCxxClassElements = false;
            brace.hasNestedBraceElements = false;
            brace.cxxElementType.clear();
        }

        std::string ownerSpelling;
        if (selected.instance || !ownerType.empty())
            if (!CxxSpellingForCflatType(ownerType, ownerSpelling))
            {
                error = "the C++ receiver type is not registered";
                return false;
            }

        auto braceForArgument = [&](size_t index) -> const CxxBraceArgument* {
            for (const auto& brace : braceArguments)
                if (brace.argumentIndex == index) return &brace;
            return nullptr;
        };
        auto cflatTypeOf = [&](const NamedVariable& arg) {
            std::string type = !arg.LiteralIdentity.empty()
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
                    if (bits == 1) type = "bool";
                    else if (llvm::dyn_cast_or_null<llvm::ConstantInt>(arg.Primary) != nullptr)
                        type = bits > 32 ? "i64" : "int";
                    else type = bits <= 8 ? "i8" : bits <= 16 ? "short"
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
        auto braceElementParameterSpelling = [&](const NamedVariable& element) {
            const std::string cflatType = cflatTypeOf(element);
            if (cflatType.empty()) return std::string();
            const bool stringLiteral = [&] {
                auto* constant = llvm::dyn_cast_or_null<llvm::Constant>(element.Primary);
                return constant != nullptr && IsStringLiteralConstant(constant);
            }();
            if ((element.TypeAndValue.TypeName == "char"
                    && element.TypeAndValue.Pointer && element.IsRvalue)
                || stringLiteral)
                return std::string("const char *");

            std::string spelling;
            // LiteralIdentity records the C++ rank of an unsuffixed literal even when its LLVM
            // value uses a narrower storage type. This lets a converting constructor choose the
            // natural `int` overload while named CFlat integers retain their declared width.
            const std::string& spellingType = !element.TypeAndValue.Pointer
                && !element.LiteralIdentity.empty() ? element.LiteralIdentity.get() : cflatType;
            if (!CxxSpellingForCflatType(spellingType, spelling)) return std::string();
            if (!element.TypeAndValue.Pointer && IsCxxRecord(element.TypeAndValue.TypeName))
            {
                if (!element.IsRvalue) return "const " + spelling + " &";
                return spelling + " &&";
            }
            return spelling;
        };
        std::vector<std::string> parameterSpellings;
        std::vector<std::string> callArguments;
        std::vector<CxxDiagnosticWrapper::Slot> diagnosticSlots;
        auto recordDiagnosticSlots = [&](size_t first, size_t last, size_t argumentIndex) {
            if (first == last) return;
            if (diagnosticSlots.size() < last) diagnosticSlots.resize(last);
            const size_t userArgument = argumentIndex + (selected.instance ? 0u : 1u);
            const std::string parameterName = argumentIndex < selected.paramNames.size()
                ? selected.paramNames[argumentIndex] : std::string();
            for (size_t index = first; index < last; ++index)
                diagnosticSlots[index] = { userArgument, parameterName };
        };
        std::map<size_t, std::pair<size_t, size_t>> classWrapperParams;
        // Backed scalar lists: argument index -> (thunk parameter index, element spelling).
        std::map<size_t, std::pair<size_t, std::string>> scalarBackedParams;
        // Converted class lists: argument index -> (caller array parameter index, element type).
        std::map<size_t, std::pair<size_t, std::string>> convertedClassBackedParams;
        std::string wrapperBodyPrefix;
        bool wrapperNeedsInitializerList = false;
        bool wrapperNeedsPlacementNew = false;
        size_t flatParameterIndex = 0;
        if (selected.instance)
        {
            const NamedVariable& receiver = arguments.front();
            std::string receiverSpelling = selected.isConst ? "const " : "";
            receiverSpelling += ownerSpelling;
            if (receiver.TypeAndValue.Pointer)
            {
                receiverSpelling += " *";
                callArguments.push_back("p0->" + memberName);
            }
            else
            {
                receiverSpelling += " &";
                callArguments.push_back("p0." + memberName);
            }
            parameterSpellings.push_back(std::move(receiverSpelling));
            flatParameterIndex = 1;
        }
        for (size_t i = selected.instance ? 1u : 0u; i < arguments.size(); ++i)
        {
            const size_t diagnosticSlotStart = flatParameterIndex;
            const auto* brace = braceForArgument(i);
            if (brace != nullptr)
            {
                const std::string targetParameter = i < selected.paramTypes.size()
                    ? selected.paramTypes[i] : std::string();
                if (!brace->hasCxxClassElements && !brace->elements.empty()
                    && !brace->hasNestedBraceElements
                    && CxxBraceContainerKindOf(targetParameter)
                        == CxxBraceContainerKind::InitializerList)
                {
                    const std::string elementType = targetElementSpelling(targetParameter);
                    TypeAndValue mappedElement;
                    if (!elementType.empty()
                        && MapCTypeToTypeAndValue(elementType, mappedElement, true)
                        && !mappedElement.Pointer && IsCxxRecord(mappedElement.TypeName))
                    {
                        const size_t dataIndex = flatParameterIndex++;
                        parameterSpellings.push_back(elementType + " *");
                        convertedClassBackedParams[brace->argumentIndex] = {
                            dataIndex, elementType };
                        wrapperNeedsPlacementNew = true;
                        for (size_t element = 0; element < brace->elements.size(); ++element)
                        {
                            const auto& source = brace->elements[element];
                            const std::string sourceParameter = braceElementParameterSpelling(source);
                            if (sourceParameter.empty())
                            {
                                error = "a C++ brace-list element has no C++ spelling";
                                return false;
                            }
                            const size_t parameterIndex = flatParameterIndex++;
                            parameterSpellings.push_back(sourceParameter);
                            std::string expression = "p" + std::to_string(parameterIndex);
                            if (!source.TypeAndValue.Pointer && IsCxxRecord(cflatTypeOf(source)))
                            {
                                std::string sourceType;
                                if (!CxxSpellingForCflatType(cflatTypeOf(source), sourceType))
                                {
                                    error = "a C++ brace-list class element has no C++ spelling";
                                    return false;
                                }
                                if (source.IsRvalue)
                                    expression = "static_cast<" + sourceType + " &&>(" + expression + ")";
                            }
                            wrapperBodyPrefix += "::new (p" + std::to_string(dataIndex) + " + "
                                + std::to_string(element) + ") " + elementType + "([&]() -> "
                                + elementType + " { return " + expression + "; }()); ";
                        }
                        const std::string listType = StripCxxRefAndCv(targetParameter);
                        const std::string il = "__cflat_converted_il_"
                            + std::to_string(brace->argumentIndex);
                        wrapperNeedsInitializerList = true;
                        wrapperBodyPrefix += CxxInitializerListOverStorage(
                            listType, il, "p" + std::to_string(dataIndex),
                            std::to_string(brace->elements.size()));
                        callArguments.push_back(listType + "(" + il + ")");
                        recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                        continue;
                    }
                }
                // NESTAGG: a nested brace list into a by-value aggregate: each leaf is a wrapper
                // parameter, and the wrapper's braces nest as the source's do.
                if (brace->hasNestedBraceElements
                    && CxxBraceContainerKindOf(targetParameter) == CxxBraceContainerKind::Unsupported)
                {
                    std::string nestedError;
                    std::string nestedCall;
                    std::vector<NamedVariable> leaves;
                    const size_t paramsBefore = parameterSpellings.size();
                    const size_t indexBefore = flatParameterIndex;
                    if (CxxNestedBraceAggregateCall(brace->elements, StripCxxRefAndCv(targetParameter),
                            flatParameterIndex, parameterSpellings, leaves, nestedCall, nestedError))
                    {
                        for (auto& owned : braceArguments)
                            if (owned.argumentIndex == brace->argumentIndex) owned.wrapperArguments = std::move(leaves);
                        callArguments.push_back(std::move(nestedCall));
                        recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                        continue;
                    }
                    if (!nestedError.empty())
                    {
                        error = nestedError;
                        return false;
                    }
                    // Not provable as a per-leaf aggregate: the existing route decides, unchanged.
                    parameterSpellings.resize(paramsBefore);
                    flatParameterIndex = indexBefore;
                }
                if (brace->hasCxxClassElements)
                {
                    const CxxBraceContainerKind kind = CxxBraceContainerKindOf(targetParameter);
                    const CxxBraceContainerKind effectiveKind = kind == CxxBraceContainerKind::Unsupported
                        && isBareCxxClass(targetParameter)
                        ? CxxBraceContainerKind::PointerPairClass : kind;
                    if (effectiveKind == CxxBraceContainerKind::Unsupported)
                    {
                        error = "C++ brace-list parameter is not a supported pointer-pair container";
                        return false;
                    }
                    const bool convertElements = classElementsNeedConversion(*brace, targetParameter);
                    if (convertElements)
                    {
                        const std::string elementType = targetElementSpelling(targetParameter);
                        if (elementType.empty())
                        {
                            error = "C++ brace-list parameter has no recoverable element class type";
                            return false;
                        }
                        if (effectiveKind == CxxBraceContainerKind::InitializerList)
                        {
                            const size_t dataIndex = flatParameterIndex++;
                            parameterSpellings.push_back("const " + elementType + " *");
                            const size_t countIndex = flatParameterIndex++;
                            parameterSpellings.push_back("size_t");
                            classWrapperParams[brace->argumentIndex] = { dataIndex, countIndex };
                            const std::string listType = "std::initializer_list<" + elementType + ">";
                            const std::string il = "__cflat_converted_il_"
                                + std::to_string(brace->argumentIndex);
                            wrapperNeedsInitializerList = true;
                            wrapperBodyPrefix += CxxInitializerListOverStorage(
                                listType, il, "p" + std::to_string(dataIndex),
                                "p" + std::to_string(countIndex));
                            callArguments.push_back(listType + "(" + il + ")");
                            recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                            continue;
                        }
                        std::string braceContainer = StripCxxRefAndCv(targetParameter);
                        while (!braceContainer.empty() && braceContainer.back() == '*')
                        {
                            braceContainer.pop_back();
                            while (!braceContainer.empty()
                                   && std::isspace((unsigned char)braceContainer.back()))
                                braceContainer.pop_back();
                        }
                        std::string convertedElements;
                        std::string callerArray;
                        size_t callerArrayIndex = static_cast<size_t>(-1);
                        const bool callerBacked = effectiveKind == CxxBraceContainerKind::InitializerList
                            || effectiveKind == CxxBraceContainerKind::ArrayRef
                            || effectiveKind == CxxBraceContainerKind::PointerPairClass;
                        if (callerBacked)
                        {
                            wrapperNeedsPlacementNew = true;
                            callerArrayIndex = flatParameterIndex++;
                            callerArray = "p" + std::to_string(callerArrayIndex);
                            parameterSpellings.push_back(elementType + " *");
                            convertedClassBackedParams[brace->argumentIndex] = {
                                callerArrayIndex, elementType };
                        }
                        for (size_t element = 0; element < brace->elements.size(); ++element)
                        {
                            const auto& source = brace->elements[element];
                            const std::string sourceParameter = braceElementParameterSpelling(source);
                            if (sourceParameter.empty())
                            {
                                error = "a C++ brace-list element has no C++ spelling";
                                return false;
                            }
                            const size_t parameterIndex = flatParameterIndex++;
                            parameterSpellings.push_back(sourceParameter);
                            std::string sourceType = cflatTypeOf(source);
                            if (!source.TypeAndValue.Pointer && IsCxxRecord(sourceType))
                            {
                                std::string sourceSpelling;
                                if (!CxxSpellingForCflatType(sourceType, sourceSpelling))
                                {
                                    error = "a C++ brace-list class element has no C++ spelling";
                                    return false;
                                }
                                sourceType = sourceSpelling;
                            }
                            std::string expression = "p" + std::to_string(parameterIndex);
                            if (!source.TypeAndValue.Pointer && IsCxxRecord(cflatTypeOf(source))
                                && source.IsRvalue)
                                expression = "static_cast<" + sourceType + " &&>(" + expression + ")";
                            if (callerBacked)
                                wrapperBodyPrefix += "::new (" + callerArray + " + "
                                    + std::to_string(element) + ") " + elementType + "(" + expression
                                    + "); ";
                            else
                            {
                                if (!convertedElements.empty()) convertedElements += ", ";
                                convertedElements += elementType + "(" + expression + ")";
                            }
                        }
                        if (effectiveKind == CxxBraceContainerKind::InitializerList)
                        {
                            wrapperNeedsInitializerList = true;
                            const std::string listType = "std::initializer_list<" + elementType + ">";
                            if (callerBacked)
                            {
                                const std::string il = "__cflat_converted_il_"
                                    + std::to_string(brace->argumentIndex);
                                wrapperBodyPrefix += CxxInitializerListOverStorage(
                                    listType, il, callerArray, brace->elements.size());
                                callArguments.push_back(listType + "(" + il + ")");
                            }
                            else
                                callArguments.push_back(listType + "{" + convertedElements + "}");
                        }
                        else if (effectiveKind == CxxBraceContainerKind::Vector)
                        {
                            callArguments.push_back(braceContainer + "{" + convertedElements + "}");
                        }
                        else
                        {
                            const std::string arrayName = callerBacked ? callerArray
                                : "__cflat_brace_array_" + std::to_string(brace->argumentIndex);
                            if (!callerBacked)
                                wrapperBodyPrefix += elementType + " " + arrayName + "[] = {"
                                    + convertedElements + "}; ";
                            callArguments.push_back(braceContainer + "(" + arrayName + ", "
                                                    + std::to_string(brace->elements.size()) + ")");
                        }
                        recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                        continue;
                    }
                    if (brace->hasMixedElements
                        || (brace->cxxElementType.empty() && !brace->hasNestedBraceElements))
                    {
                        error = "brace arguments must contain values of one C++ class type";
                        return false;
                    }
                    if (effectiveKind == CxxBraceContainerKind::InitializerList)
                    {
                        const std::string elementType = targetElementSpelling(targetParameter);
                        if (elementType.empty())
                        {
                            error = "C++ initializer_list parameter has no recoverable element class type";
                            return false;
                        }
                        const size_t dataIndex = flatParameterIndex++;
                        parameterSpellings.push_back("const " + elementType + " *");
                        const size_t countIndex = flatParameterIndex++;
                        parameterSpellings.push_back("size_t");
                        classWrapperParams[brace->argumentIndex] = { dataIndex, countIndex };
                        const std::string listType = "std::initializer_list<" + elementType + ">";
                        const std::string il = "__cflat_il_" + std::to_string(i);
                        wrapperNeedsInitializerList = true;
                        wrapperBodyPrefix += CxxInitializerListOverStorage(
                            listType, il, "p" + std::to_string(dataIndex),
                            "p" + std::to_string(countIndex));
                        callArguments.push_back(listType + "(" + il + ")");
                        recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                        continue;
                    }
                    std::string braceType = CxxBraceElementSpelling(*brace, targetParameter);
                    if (braceType.empty())
                    {
                        error = "brace arguments must contain values of one C++ class type";
                        return false;
                    }
                    std::string braceContainer = StripCxxRefAndCv(targetParameter);
                    while (!braceContainer.empty() && braceContainer.back() == '*')
                    {
                        braceContainer.pop_back();
                        while (!braceContainer.empty()
                               && std::isspace((unsigned char)braceContainer.back()))
                            braceContainer.pop_back();
                    }
                    const size_t dataIndex = flatParameterIndex++;
                    parameterSpellings.push_back("const " + braceType + " *");
                    const size_t countIndex = flatParameterIndex++;
                    parameterSpellings.push_back("size_t");
                    classWrapperParams[brace->argumentIndex] = { dataIndex, countIndex };
                    std::string braceCall = braceContainer + "(p" + std::to_string(dataIndex) + ", ";
                    if (effectiveKind == CxxBraceContainerKind::Vector)
                        braceCall += "p" + std::to_string(dataIndex) + " + p"
                            + std::to_string(countIndex);
                    else
                        braceCall += "p" + std::to_string(countIndex);
                    braceCall += ")";
                    callArguments.push_back(std::move(braceCall));
                    recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                    continue;
                }
                if (const std::string element = scalarBackedElement(*brace, targetParameter);
                    !element.empty())
                {
                    const size_t dataIndex = flatParameterIndex++;
                    const std::string il = "__cflat_il_" + std::to_string(i);
                    const bool list = CxxBraceContainerKindOf(targetParameter)
                        == CxxBraceContainerKind::InitializerList;
                    const std::string container = StripCxxRefAndCv(targetParameter);
                    const std::string listType = list ? container
                                                      : "std::initializer_list<" + element + ">";
                    wrapperNeedsInitializerList = true;
                    parameterSpellings.push_back("const " + element + " *");
                    wrapperBodyPrefix += CxxInitializerListOverStorage(
                        listType, il, "p" + std::to_string(dataIndex), brace->elements.size());
                    // A prvalue list binds any list parameter; a class keeps the list's own
                    // copy-list-initialization (`{il}` reaches its initializer_list constructor).
                    if (list)
                        callArguments.push_back(listType + "(" + il + ")");
                    else
                        callArguments.push_back((CxxBraceTargetElementSpelling(container).empty()
                            ? std::string() : container) + "{" + il + "}");
                    scalarBackedParams[brace->argumentIndex] = { dataIndex, element };
                    recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                    continue;
                }
                std::string braceType = CxxBraceElementSpelling(
                    *brace, targetParameter);
                if (!brace->elements.empty() && braceType.empty())
                {
                    error = "brace arguments must contain scalar values of one type";
                    return false;
                }
                // The thunk list is formed from parameters already converted to the element type,
                // so C++ never sees a narrowing the source list has: check it here.
                if (braceType == CxxBraceTargetElementSpelling(targetParameter)
                    && !CheckCxxBraceNarrowing(*brace, braceType,
                           ownerType.empty() ? functionName : ownerType + "." + memberName,
                           "parameter", error))
                    return false;
                std::string braceContainer = i < selected.paramTypes.size()
                    ? StripCxxRefAndCv(selected.paramTypes[i]) : std::string();
                while (!braceContainer.empty() && braceContainer.back() == '*')
                {
                    braceContainer.pop_back();
                    while (!braceContainer.empty()
                           && std::isspace((unsigned char)braceContainer.back()))
                        braceContainer.pop_back();
                }
                // OVBRACE2: an aggregate's thunk list keeps each element's own type and the wrapper's
                // -Wno-everything hides clang's narrowing error, so check each element against its field.
                if (!brace->hasNestedBraceElements && !CxxBraceParameterIsPointer(targetParameter)
                    && CxxBraceTargetElementSpelling(braceContainer).empty())
                    for (size_t element = 0; element < brace->elements.size(); ++element)
                    {
                        std::string field;
                        if (!CxxAggregateFieldCtype(braceContainer, element, field)) break;
                        if (CxxBraceFieldIsReference(field)) continue;
                        CxxBraceArgument single;
                        single.elements.push_back(brace->elements[element]);
                        single.firstElementNumber = brace->firstElementNumber + element;
                        if (!CheckCxxBraceNarrowing(single, StripCxxRefAndCv(field),
                                ownerType.empty() ? functionName : ownerType + "." + memberName,
                                "field", error))
                            return false;
                    }
                std::string braceCall = CxxBraceTargetElementSpelling(braceContainer).empty()
                    ? "{" : braceContainer + "{";
                for (size_t element = 0; element < brace->elements.size(); ++element)
                {
                    if (element != 0) braceCall += ", ";
                    parameterSpellings.push_back(CxxBraceElementParameterSpelling(
                        brace->elements[element], braceType,
                        CxxBraceTargetElementSpelling(braceContainer).empty() ? braceContainer : std::string(),
                        element));
                    braceCall += "p" + std::to_string(flatParameterIndex++);
                }
                braceCall += "}";
                callArguments.push_back(std::move(braceCall));
            }
            else
            {
                if (i >= selected.paramTypes.size())
                {
                    error = "the C++ declaration has too few parameters for this call";
                    return false;
                }
                // CVTIE: a function-pointer spelling has no room for a trailing parameter name.
                TypeAndValue mappedSlot;
                const std::string& paramSpelling = selected.paramTypes[i];
                /*
                 * CONSTBR: a const scalar lvalue beside a brace list keeps its const at a non-const scalar `T&`
                 * (NBCONST's rule for brace elements), so clang refuses the binding inside the wrapper.
                 */
                const std::string referentName = StripCxxRefAndCv(paramSpelling);
                const bool mutableScalarRef = !paramSpelling.starts_with("const ")
                    && paramSpelling.ends_with("&") && !paramSpelling.ends_with("&&")
                    && paramSpelling.find('*') == std::string::npos
                    && (IsPrimitiveTypeName(referentName)
                        || (i < arguments.size() && CxxEnumArgumentMatchesReferent(arguments[i], referentName)));
                // DIRECTBR: likewise a moved const scalar at a non-const `T&&` (a const xvalue never binds it).
                const bool movedConstAtRvalue = paramSpelling.ends_with("&&") && !paramSpelling.starts_with("const ")
                    && paramSpelling.find('*') == std::string::npos && i < arguments.size()
                    && arguments[i].IsExplicitMove && !arguments[i].TypeAndValue.Pointer
                    && !IsCxxRecord(arguments[i].TypeAndValue.TypeName)
                    && (arguments[i].TypeAndValue.IsConstObject() || IsCxxConstScalarSource(arguments[i]));
                if (movedConstAtRvalue)
                {
                    const std::string constSpelling = "const " + paramSpelling;
                    parameterSpellings.push_back(constSpelling);
                    callArguments.push_back("static_cast<" + constSpelling + ">(p"
                        + std::to_string(flatParameterIndex++) + ")");
                    recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                    continue;
                }
                if (mutableScalarRef && i < arguments.size() && !ConstSiblingSpelling(arguments[i]).empty())
                {
                    parameterSpellings.push_back("const " + paramSpelling);
                    callArguments.push_back("p" + std::to_string(flatParameterIndex++));
                    recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
                    continue;
                }
                parameterSpellings.push_back(
                    CxxSpellingIsFunctionReference(paramSpelling)
                        || (MapCTypeToTypeAndValue(paramSpelling, mappedSlot, true)
                            && mappedSlot.IsFunctionPointer && !mappedSlot.IsAlias)
                        ? "__typeof__(" + paramSpelling + ")" : paramSpelling);
                // DIRECTBR: a named `T&&` parameter is an lvalue; forward it as the xvalue it binds.
                const std::string parameterName = "p" + std::to_string(flatParameterIndex++);
                callArguments.push_back(paramSpelling.ends_with("&&") && !CxxSpellingIsFunctionReference(paramSpelling)
                    ? "static_cast<" + paramSpelling + ">(" + parameterName + ")" : parameterName);
            }
            recordDiagnosticSlots(diagnosticSlotStart, flatParameterIndex, i);
        }

        std::string targetCall = selected.instance
            ? callArguments.front() + "("
            : (ownerType.empty() ? selected.target : ownerSpelling + "::" + memberName) + "(";
        const size_t firstUserArgument = selected.instance ? 1u : 0u;
        for (size_t i = firstUserArgument; i < callArguments.size(); ++i)
        {
            if (i != firstUserArgument) targetCall += ", ";
            targetCall += callArguments[i];
        }
        targetCall += ")";

        std::string hashKey = functionName + ownerType + targetCall;
        for (const auto& param : parameterSpellings) hashKey += param;
        for (const auto& brace : braceArguments)
        {
            hashKey += "|brace|";
            hashKey += std::to_string(brace.parameterIndex);
            hashKey += std::to_string(brace.elements.size());
            hashKey += CxxBraceElementSpelling(brace, brace.parameterIndex < selected.paramTypes.size()
                                                       ? selected.paramTypes[brace.parameterIndex] : std::string());
        }
        const std::string wrapperName = std::format("__cflat_tpl_{:016x}", HashWrapperKey(hashKey));
        // Diagnostics only: a function wrapper has no hidden destination, so ownerType stays empty.
        cxxDiagnosticWrappers_[wrapperName] = { ownerType.empty()
            ? SpellFunctionSymbol(*this, functionName) : DisplayCxxClassName(ownerType) + "." + memberName,
            std::string(), std::move(diagnosticSlots) };
        std::string wrapperSource = classWrapperParams.empty() && wrapperBodyPrefix.empty()
            && !wrapperNeedsInitializerList && !wrapperNeedsPlacementNew
            ? std::string() : "#include <cstddef>\n";
        if (wrapperNeedsInitializerList || wrapperNeedsPlacementNew)
            wrapperSource = "#include <cstddef>\n#include <initializer_list>\n";
        if (wrapperNeedsPlacementNew) wrapperSource += "#include <new>\n";
        const bool returnsVoid = TrimCxxBraceType(selected.retType) == "void";
        wrapperSource += "extern \"C\" " + std::string(returnsVoid ? "void" : "auto")
            + " " + wrapperName + "(";
        for (size_t i = 0; i < parameterSpellings.size(); ++i)
        {
            if (i != 0) wrapperSource += ", ";
            wrapperSource += parameterSpellings[i] + " p" + std::to_string(i);
        }
        wrapperSource += ")";
        if (selected.isNoexcept) wrapperSource += " noexcept";
        wrapperSource += " { " + wrapperBodyPrefix;
        if (!returnsVoid) wrapperSource += "return ";
        wrapperSource += targetCall + "; }\n";

        size_t groupIndex = static_cast<size_t>(-1);
        if (ownerType.empty())
        {
            auto it = cxxFunctionOwnerGroup_.find(functionName);
            if (it != cxxFunctionOwnerGroup_.end()) groupIndex = it->second;
            else if (selected.isTemplate)
                if (auto templateOwner = cxxFunctionTemplateOwnerGroup_.find(functionName);
                    templateOwner != cxxFunctionTemplateOwnerGroup_.end())
                    groupIndex = templateOwner->second;
        }
        else
        {
            auto it = cxxTypeOwnerGroup_.find(ownerType);
            if (it != cxxTypeOwnerGroup_.end()) groupIndex = it->second;
        }
        if (groupIndex == static_cast<size_t>(-1))
        {
            error = "the C++ declaration's import group is unavailable";
            return false;
        }
        CxxRequestGroup group = ownerType.empty()
            ? MakeCxxRequestGroup(groupIndex, {})
            : MakeCxxClassRequestGroup(groupIndex, ownerType);
        if (group.headers.empty())
        {
            error = "the C++ declaration's import group is unavailable";
            return false;
        }
        CxxRequestGroupScope groupScope(*this, &group);
        CSigEntry bound;
        std::string wrapperError;
        if (!RequestGeneratedCxxWrapper(group, wrapperSource, wrapperName, "BRACE",
                                         bound, wrapperError))
        {
            error = std::format("C++ brace argument call '{}' does not match (clang: {})",
                                ownerType.empty() ? functionName : ownerType + "." + memberName,
                                FirstCxxErrorLine(wrapperError));
            return false;
        }
        /*
         * DIRECTBR: registered under its own name, so the call binds this pick: CFlat's ranking cannot
         * tell overloads that differ only by reference binding (`int&` / `const int&` / `int&&`) apart.
         */
        const std::string& registeredName = wrapperName;
        bound.name = registeredName;
        RegisterCSignatures({ bound }, selected.file.empty() ? group.headers.front() : selected.file);
        bool registered = false;
        if (auto it = functionTable.find(registeredName); it != functionTable.end())
            for (const auto& symbol : it->second)
                if (symbol.External && symbol.UniqueName == wrapperName)
                { registered = true; break; }
        if (!registered)
        {
            error = "the generated C++ brace wrapper could not be registered";
            return false;
        }
        for (auto& brace : braceArguments)
        {
            auto backed = scalarBackedParams.find(brace.argumentIndex);
            if (backed == scalarBackedParams.end()) continue;
            TypeAndValue elementType;
            llvm::Type* elementTy = MapCTypeToTypeAndValue(backed->second.second, elementType, true)
                ? GetType(elementType) : nullptr;
            if (elementTy == nullptr || (!elementTy->isIntegerTy() && !elementTy->isFloatingPointTy())
                || backed->second.first >= bound.params.size())
            {
                error = std::format("C++ brace-list element type '{}' has no scalar layout",
                                    backed->second.second);
                return false;
            }
            NamedVariable data;
            if (!EmitCxxBraceBacking(brace, elementType, elementTy, bound.params[backed->second.first],
                                     ownerType.empty() ? functionName : ownerType + "." + memberName,
                                     "parameter", data, error))
                return false;
            brace.wrapperArguments.clear();
            brace.wrapperArguments.push_back(std::move(data));
        }
        for (auto& brace : braceArguments)
        {
            const std::string targetParameter = brace.parameterIndex < selected.paramTypes.size()
                ? selected.paramTypes[brace.parameterIndex] : std::string();
            const bool initializerListTarget = CxxBraceContainerKindOf(targetParameter)
                == CxxBraceContainerKind::InitializerList;
            if (!brace.hasCxxClassElements
                || (classElementsNeedConversion(brace, targetParameter)
                    && !initializerListTarget)
                || (brace.hasNestedBraceElements
                    && CxxBraceContainerKindOf(targetParameter) == CxxBraceContainerKind::Unsupported))
                continue;
            auto params = classWrapperParams.find(brace.argumentIndex);
            if (params == classWrapperParams.end()
                || params->second.first >= bound.params.size()
                || params->second.second >= bound.params.size())
            {
                error = "the generated C++ brace wrapper has an unexpected parameter layout";
                return false;
            }
            const std::string targetElement = targetElementSpelling(targetParameter);
            TypeAndValue elementTv;
            if (targetElement.empty()
                || !MapCTypeToTypeAndValue(targetElement, elementTv, true)
                || elementTv.Pointer)
            {
                error = std::format("C++ brace-list element type '{}' has no class layout",
                                    targetElement);
                return false;
            }
            llvm::Type* elementTy = GetType(elementTv);
            if (elementTy == nullptr || !elementTy->isSized())
            {
                error = std::format("C++ brace-list element type '{}' has no sized layout",
                                    brace.cxxElementType);
                return false;
            }
            llvm::Value* dataPtr = nullptr;
            if (brace.hasPreconstructedClassBacking)
            {
                if (ResolveTypeAlias(brace.preconstructedClassElementType)
                    != ResolveTypeAlias(elementTv.TypeName)
                    || brace.preconstructedClassData == nullptr)
                {
                    error = "the preconstructed C++ brace backing has a different element type";
                    return false;
                }
                dataPtr = brace.preconstructedClassData;
            }
            else
            {
                const uint64_t align = GetEffectiveAlignmentForType(elementTv.TypeName, elementTy);
                auto* arrayTy = llvm::ArrayType::get(elementTy, brace.elements.size());
                auto* array = AllocaAtEntry(arrayTy, nullptr, "cxx.brace.array", align);
                std::vector<llvm::Value*> slots;
                slots.reserve(brace.elements.size());
                for (size_t element = 0; element < brace.elements.size(); ++element)
                {
                    auto* dst = builder->CreateInBoundsGEP(
                        arrayTy, array, { builder->getInt64(0), builder->getInt64(element) },
                        "cxx.brace.element");
                    if (!EmitCxxBraceElementToSlot(brace.elements[element], elementTv.TypeName, dst,
                            "into a brace-list element", error, false))
                        return false;
                    slots.push_back(dst);
                }
                if (IsForeignNontrivialCxxClass(elementTv.TypeName))
                    for (auto* slot : slots) RegisterOwnedStructTemp(slot, elementTv.TypeName);

                dataPtr = builder->CreateInBoundsGEP(
                    arrayTy, array, { builder->getInt64(0), builder->getInt64(0) },
                    "cxx.brace.data");
            }
            NamedVariable data;
            data.TypeAndValue = bound.params[params->second.first];
            data.TypeAndValue.VariableName.clear();
            data.Primary = dataPtr;
            data.BaseType = dataPtr->getType();
            data.Storage = nullptr;
            data.IsRvalue = true;

            TypeAndValue countTv = bound.params[params->second.second];
            llvm::Type* countTy = GetType(countTv);
            if (countTy == nullptr || !countTy->isIntegerTy())
            {
                error = "the generated C++ brace wrapper's size parameter is not an integer";
                return false;
            }
            NamedVariable count;
            count.TypeAndValue = countTv;
            count.TypeAndValue.VariableName.clear();
            count.Primary = llvm::ConstantInt::get(countTy, brace.elements.size());
            count.BaseType = countTy;
            count.Storage = nullptr;
            count.IsRvalue = true;
            brace.wrapperArguments.clear();
            brace.wrapperArguments.push_back(std::move(data));
            brace.wrapperArguments.push_back(std::move(count));
        }
        for (auto& brace : braceArguments)
        {
            auto backed = convertedClassBackedParams.find(brace.argumentIndex);
            if (backed == convertedClassBackedParams.end()) continue;
            TypeAndValue elementType;
            if (!MapCTypeToTypeAndValue(backed->second.second, elementType, true))
            {
                error = std::format("C++ brace-list element type '{}' has no class layout",
                                    backed->second.second);
                return false;
            }
            llvm::Type* elementTy = GetType(elementType);
            if (elementTy == nullptr || !elementTy->isSized()
                || backed->second.first >= bound.params.size())
            {
                error = std::format("C++ brace-list element type '{}' has no class layout",
                                    backed->second.second);
                return false;
            }
            const uint64_t align = GetEffectiveAlignmentForType(backed->second.second, elementTy);
            auto* arrayTy = llvm::ArrayType::get(elementTy, brace.elements.size());
            auto* array = AllocaAtEntry(arrayTy, nullptr, "cxx.brace.converted", align);
            std::vector<llvm::Value*> slots;
            slots.reserve(brace.elements.size());
            for (size_t element = 0; element < brace.elements.size(); ++element)
            {
                auto* dst = builder->CreateInBoundsGEP(
                    arrayTy, array, { builder->getInt64(0), builder->getInt64(element) },
                    "cxx.brace.converted.element");
                slots.push_back(dst);
            }
            if (IsForeignNontrivialCxxClass(elementType.TypeName))
                for (auto* slot : slots)
                    RegisterOwnedStructTemp(slot, elementType.TypeName);
            auto* dataPtr = builder->CreateInBoundsGEP(
                arrayTy, array, { builder->getInt64(0), builder->getInt64(0) },
                "cxx.brace.converted.data");
            NamedVariable data;
            data.TypeAndValue = bound.params[backed->second.first];
            data.TypeAndValue.VariableName.clear();
            data.Primary = dataPtr;
            data.BaseType = dataPtr->getType();
            data.Storage = nullptr;
            data.IsRvalue = true;
            brace.wrapperArguments.clear();
            brace.wrapperArguments.push_back(std::move(data));
            brace.wrapperArguments.insert(brace.wrapperArguments.end(), brace.elements.begin(),
                                          brace.elements.end());
        }
        ExpandCxxBraceArguments(arguments, braceArguments);
        inheritedMiss.reset();
        lastCxxBraceFunctionWrapper_ = wrapperName;
        return true;
}

