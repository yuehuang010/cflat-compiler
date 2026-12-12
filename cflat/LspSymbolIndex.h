#pragma once
#include <string>
#include <vector>
#include <map>
#include <tuple>
#include <unordered_map>

enum class SymbolKind { Function, Struct, Interface, Namespace, TypeAlias, Field, Variable };

struct VariableInfo
{
    std::string typeName;
    std::string displayTypeName;
    std::string file;
    int line = 0;    // 1-based; 0 means no location recorded
    int column = 0;  // 0-based
};

struct SymbolDef
{
    std::string name;
    std::string displayName;
    SymbolKind kind;
    std::string file;
    int line;      // 1-based (ANTLR convention)
    int column;    // 0-based
    std::string signatureMarkdown;
    std::string docComment;
    std::vector<std::string> memberNames;
    // Signatures of additional overloads sharing this name. The index is keyed
    // by name, so without this only the last-registered overload is visible to
    // --symbol queries and hover (e.g. Math.sin showed only the float form).
    std::vector<std::string> overloadSignatures;
};

struct FunctionRange
{
    std::string name;
    std::string file;
    int startLine = 0;
    int endLine = 0;
};

struct ResolvedCallReference
{
    std::string file;
    int line = 0;
    int column = 0;
    int length = 0;
    std::string targetName;
};

// A definition that is a candidate for the "unused code" check. Recorded during
// analysis at each declaration site; consumed post-analysis by the LSP server,
// which cross-references it against an identifier-occurrence scan of the document.
struct UnusedCandidate
{
    std::string name;
    SymbolKind kind = SymbolKind::Variable;
    std::string file;
    int line = 0;   // 1-based
    int col = 0;    // 0-based
    bool isExported = false;     // function/global with external linkage - never flagged
    bool hasDestructor = false;  // local whose type has a destructor (RAII) - never flagged
};

class LspSymbolIndex
{
public:
    void Register(SymbolKind kind, const std::string& name, const std::string& file,
                  int line, int col, const std::string& sig,
                  const std::vector<std::string>& members = {},
                  const std::string& docComment = {},
                  const std::string& displayName = {});
    void RemoveFunctionAliases(const std::string& name);
    void RegisterDefinition(const SymbolDef& def);
    void RegisterFunctionRange(const std::string& name, const std::string& file,
                               int startLine, int endLine);
    void RegisterResolvedCall(const std::string& file, int line, int column,
                              int length, const std::string& targetName);
    const SymbolDef* LookupResolvedCall(const std::string& file, int line,
                                        int column) const;
    // Only a covering entry whose target's short name is `word` (the identifier at the cursor).
    const SymbolDef* LookupResolvedCall(const std::string& file, int line, int column,
                                        const std::string& word) const;
    void MergeFrom(const LspSymbolIndex& other);
    void MergeVariablesFrom(const LspSymbolIndex& other);
    const SymbolDef* Lookup(const std::string& name) const;
    std::vector<const SymbolDef*> LookupPrefix(const std::string& prefix) const;
    void Clear();
    // Replace all occurrences of fromFile with toFile in registered symbol locations.
    void RemapFile(const std::string& fromFile, const std::string& toFile);

    void RegisterVariable(const std::string& varName, const std::string& typeName);
    void RegisterVariable(const std::string& varName, const std::string& typeName,
                          const std::string& displayTypeName);
    // Overload: also records the variable's source location for go-to-definition.
    void RegisterVariable(const std::string& varName, const std::string& typeName,
                          const std::string& file, int line, int column,
                          const std::string& displayTypeName = {});
    const std::string* LookupVariableType(const std::string& varName) const;
    const VariableInfo* LookupVariable(const std::string& varName) const;
    const VariableInfo* LookupVariable(const std::string& varName,
                                       const std::string& preferredFile) const;
    const VariableInfo* LookupVariable(const std::string& varName,
                                       const std::string& preferredFile,
                                       int queryLine, int scopeStartLine,
                                       int scopeEndLine) const;

    // Unused-code candidates (declarations that may turn out to be unreferenced).
    void RegisterCandidate(const UnusedCandidate& cand);
    const std::vector<UnusedCandidate>& Candidates() const { return candidates_; }

    // All registered symbols, keyed by name. Used by the unused-import check to map
    // a resolved import file to the set of symbol names it defines.
    const std::unordered_map<std::string, SymbolDef>& Symbols() const { return symbols_; }
    const std::unordered_map<std::string, VariableInfo>& Variables() const { return variables_; }

    size_t SymbolCount() const { return symbols_.size(); }
    std::vector<const FunctionRange*> FunctionsEnclosing(const std::string& file, int line) const;
    // Every function defined in the given file, ordered by start line.
    std::vector<const FunctionRange*> FunctionsIn(const std::string& file) const;

private:
    static std::string DisplayTypeFor(const std::string& typeName, const std::string& displayTypeName);
    // Records `def` under its displayName for Lookup's fallback; entries are re-checked on use,
    // so an overwrite or erase in symbols_ needs no bookkeeping here.
    void NoteDisplayName(const SymbolDef& def);
    std::unordered_map<std::string, SymbolDef> symbols_;
    std::unordered_map<std::string, std::vector<std::string>> displayNameKeys_;
    std::vector<FunctionRange> functionRanges_;
    std::vector<ResolvedCallReference> resolvedCalls_;
    // (file, line, column) -> index into resolvedCalls_; first entry wins, as a linear scan would.
    std::map<std::tuple<std::string, int, int>, size_t> resolvedCallAt_;
    void RebuildResolvedCallIndex();
    std::unordered_map<std::string, VariableInfo> variables_;
    std::unordered_map<std::string, std::vector<VariableInfo>> variableLocations_;
    std::vector<UnusedCandidate> candidates_;
};

const SymbolDef* LookupEnclosingNamespaceMember(
    const LspSymbolIndex* index, std::string fromNamespace, const std::string& memberPath);
std::string FindEnclosingNamespaceName(const std::string& text, int line, int character);
