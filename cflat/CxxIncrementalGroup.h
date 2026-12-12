#pragma once

#include "CClangExtract.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class CxxIncrementalGroup
{
public:
    static std::unique_ptr<CxxIncrementalGroup> Create(
        const std::vector<std::string>& args, const std::string& headerSource,
        bool verbose, std::string& error, bool tolerateDiagnostics = false,
        const cflat_cinterop::ExtractRequest* macroReq = nullptr,
        cflat_cinterop::ExtractResult* macroOut = nullptr,
        const std::vector<std::string>& noDeferBodyKeys = {}, bool forceEagerBodies = false);

    ~CxxIncrementalGroup();

    bool PrecheckSpelling(const std::string& spelling, std::string& error);
    bool HasPrefixSource(const std::string& source) const;
    std::string UnseenPrefixSource(const std::string& source) const;
    void RememberPrefixSource(const std::string& source);
    bool HasDemandChunkSource(const std::string& source) const;
    // A replayed demand chunk keeps its stored order: new chunks number above it.
    void NoteReplayedDemandOrder(uint64_t order);
    bool HasDemandHeaderHarvest() const;
    void SetDynamicInitializerOwners(
        cflat_cinterop::DynamicInitializerOwnerMap* owners,
        const cflat_cinterop::CxxImportOrder& importOrder);
    // The include roots (CxxRequestIncludeRoots) of the group's own import line. Macros and
    // strong definitions from files they do not reach came in through a dependency include.
    void SetOwnIncludeRoots(const std::vector<std::string>& roots);
    // Every import line's #include lines (one string each, BuildCxxRequestIncludes form). A
    // prelude header sees the hidden macros of the earlier headers of its own import line.
    void SetImportLineIncludes(std::function<std::vector<std::string>()> lines);
    bool HarvestHeader(const cflat_cinterop::ExtractRequest& req,
                       cflat_cinterop::ExtractResult& out,
                       std::string& error);
    bool ParseRequest(const cflat_cinterop::ExtractRequest& req,
                      const std::string& source,
                      cflat_cinterop::ExtractResult& out,
                      std::string& error);
    // Every clang error and note the newest ParseRequest reported (empty on a clean parse).
    const std::string& LastRequestDiagnostics() const;
    // Whether the newest ParseRequest left state in this TU beyond its own top-level decls of a
    // failed (cleaned up) chunk: a kept chunk, an instantiation, an entered file, a macro, ...
    bool LastRequestLeftState() const;
    struct DiagnosticGroup
    {
        std::string text;                // the error line, then its notes
        bool noViableAtRequest = false;  // a no-viable-call error at the request's own input
        // FailureKey: the TU's failure scope, the error's real file:line:col, the Itanium name
        // of the innermost instantiation Sema reported it in, and the error line ("" outside one).
        std::string key;
        std::string message;
        bool nonPodVarargs = false;
    };
    // The same diagnostics, one entry per error.
    const std::vector<DiagnosticGroup>& LastRequestDiagnosticGroups() const;
    bool LastRequestErrorsInsideSourceRange(std::string_view source,
                                            std::string_view range) const;
    // Linkage symbols of the constructors whose failed body refused the newest ParseRequest or
    // CheckDemand (the helper selected one), the extractor's key for the member.
    const std::vector<std::string>& LastRefusedConstructors() const;
    // Definitions harvests this group recorded for its one demand pass (0: nothing to emit).
    unsigned DemandChunks() const;
    // 0: another group owns the symbol, 1: valid demand, -1: clang body error.
    int CheckDemand(const std::string& symbol, std::string& error);
    // FailureKeys of the newest CheckDemand refusal: only the groups it reported itself, or the
    // keys stored with the poisoned body verdict it quoted.
    const std::vector<std::string>& LastCheckKeys() const;
    // Leads every FailureKey of this TU: a failure in one group's TU says nothing about another's.
    void SetFailureScope(std::string scope);
    void RestorePoisonedBodies(const std::vector<std::pair<std::string, std::string>>& verdicts,
                               const std::map<std::string, std::vector<std::string>>& keys);
    // The group's demand pass: bitcode defining what of `demand` this group can provide.
    bool EmitDemandCompanion(const std::vector<std::string>& demand, std::string& bitcode,
                             cflat_cinterop::CxxDemandStats& stats, std::string& error,
                             llvm::LLVMContext* targetContext = nullptr,
                             std::unique_ptr<llvm::Module>* moduleOut = nullptr);
    std::vector<std::string> TakeLookupTaintedBodyKeys();
    // The bytes clang read for each entry of the harvested includedFiles, same order; a null
    // data() marks a file whose buffer is unavailable. Valid while this group lives.
    std::vector<std::string_view> IncludedFileBuffers() const;
    // The macro `name` as this TU's preprocessor currently defines it; false when undefined.
    struct MacroLookup
    {
        bool functionLike = false;
        bool variadic = false;
        bool systemHeader = false;   // defined in a system header (clang's file characteristic)
        std::string file;
        int line = 1;
        int col = 0;
        std::vector<std::string> params;
        std::string body;            // spelled tokens, space separated
    };
    bool LookupMacro(const std::string& name, MacroLookup& out) const;
    // Of `files`, those an #include in this TU brought in that no header in `roots` reaches: what
    // a TU of `roots` alone would not declare. A root is a path, or `<name>` for an angled
    // include (the request prologue's `<new>`). Empty when a root is not a header of this TU.
    std::unordered_set<std::string> UnreachableFiles(const std::vector<std::string>& roots,
                                                     const std::vector<std::string>& files) const;
    // Uses in generated function `name` (and the chunk-text helpers it calls) declared in a
    // header no `#include` line of `source` reaches: what the request's own TU would not have
    // declared, left here by an earlier request. One "decl (file)" each; empty when unprovable.
    // `unbindable`: some such use has no reached declaration of its name at all.
    std::vector<std::string> UsesOutsideRequestIncludes(const std::string& name,
                                                        const std::string& source,
                                                        bool* unbindable = nullptr) const;

private:
    struct Impl;
    explicit CxxIncrementalGroup(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
