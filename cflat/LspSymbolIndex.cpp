#include "LspSymbolIndex.h"
#include "CppStructName.h"
#include <algorithm>

void LspSymbolIndex::Register(SymbolKind kind, const std::string& name, const std::string& file,
                               int line, int col, const std::string& sig,
                               const std::vector<std::string>& members,
                               const std::string& docComment,
                               const std::string& displayName)
{
    SymbolDef def;
    def.name = name;
    def.displayName = displayName;
    def.kind = kind;
    def.file = file;
    def.line = line;
    def.column = col;
    // An import keyed apart from a same-named [cpp] struct shows its C++ name, as diagnostics do.
    def.signatureMarkdown = cflat_cinterop::ShowCxxImportCollisionKeys(sig);
    def.docComment = docComment;
    def.memberNames = members;

    // Function overloads share one index slot. The new registration stays the
    // primary (last-writer-wins, as before), but the signatures it displaces
    // are carried forward so queries can report the full overload set.
    auto it = symbols_.find(name);
    if (it != symbols_.end() && kind == SymbolKind::Function && it->second.kind == SymbolKind::Function)
    {
        SymbolDef& prev = it->second;
        def.overloadSignatures = std::move(prev.overloadSignatures);
        if (!prev.signatureMarkdown.empty() && prev.signatureMarkdown != def.signatureMarkdown)
        {
            auto& sigs = def.overloadSignatures;
            if (std::find(sigs.begin(), sigs.end(), prev.signatureMarkdown) == sigs.end())
                sigs.push_back(prev.signatureMarkdown);
        }
        // The new primary may itself have been displaced earlier (re-registration).
        std::erase(def.overloadSignatures, def.signatureMarkdown);
        if (def.docComment.empty())
            def.docComment = prev.docComment;
    }

    NoteDisplayName(def);
    symbols_[name] = std::move(def);
}

void LspSymbolIndex::NoteDisplayName(const SymbolDef& def)
{
    if (def.displayName.empty() || def.displayName == def.name) return;
    auto& keys = displayNameKeys_[def.displayName];
    if (keys.empty() || keys.back() != def.name) keys.push_back(def.name);
}

void LspSymbolIndex::RemoveFunctionAliases(const std::string& name)
{
    auto it = symbols_.find(name);
    if (it == symbols_.end() || it->second.kind != SymbolKind::Function) return;
    SymbolDef& def = it->second;
    auto isAlias = [](const std::string& sig) { return sig.starts_with("#define "); };
    if (isAlias(def.signatureMarkdown))
    {
        auto real = std::find_if(def.overloadSignatures.begin(), def.overloadSignatures.end(),
                                 [&](const std::string& sig) { return !isAlias(sig); });
        if (real == def.overloadSignatures.end())
        {
            symbols_.erase(it);
            return;
        }
        def.signatureMarkdown = *real;
        def.overloadSignatures.erase(real);
    }
    std::erase_if(def.overloadSignatures, isAlias);
}

void LspSymbolIndex::RegisterDefinition(const SymbolDef& def)
{
    if (def.name.empty()) return;
    NoteDisplayName(def);
    symbols_[def.name] = def;
}

void LspSymbolIndex::RegisterFunctionRange(const std::string& name, const std::string& file,
                                           int startLine, int endLine)
{
    if (name.empty() || file.empty() || startLine <= 0 || endLine < startLine)
        return;
    functionRanges_.push_back({name, file, startLine, endLine});
}

void LspSymbolIndex::RegisterResolvedCall(const std::string& file, int line, int column,
                                          int length, const std::string& targetName)
{
    if (file.empty() || line <= 0 || column < 0 || length <= 0 || targetName.empty()) return;
    ResolvedCallReference reference{file, line, column, length, targetName};
    const auto [slot, fresh] = resolvedCallAt_.try_emplace(
        std::make_tuple(file, line, column), resolvedCalls_.size());
    if (fresh) resolvedCalls_.push_back(std::move(reference));
    else resolvedCalls_[slot->second] = std::move(reference);
}

void LspSymbolIndex::RebuildResolvedCallIndex()
{
    resolvedCallAt_.clear();
    for (size_t i = 0; i < resolvedCalls_.size(); ++i)
        resolvedCallAt_.emplace(std::make_tuple(resolvedCalls_[i].file, resolvedCalls_[i].line,
                                                resolvedCalls_[i].column), i);
}

const SymbolDef* LspSymbolIndex::LookupResolvedCall(const std::string& file, int line,
                                                    int column) const
{
    for (auto it = resolvedCalls_.rbegin(); it != resolvedCalls_.rend(); ++it)
        if (it->file == file && it->line == line
            && column >= it->column && column < it->column + it->length)
            return Lookup(it->targetName);
    return nullptr;
}

const SymbolDef* LspSymbolIndex::LookupResolvedCall(const std::string& file, int line,
                                                    int column, const std::string& word) const
{
    // The short name is what RegisterResolvedCall matched against the token text.
    for (auto it = resolvedCalls_.rbegin(); it != resolvedCalls_.rend(); ++it)
    {
        if (it->file != file || it->line != line
            || column < it->column || column >= it->column + it->length)
            continue;
        const size_t dot = it->targetName.rfind('.');
        if (it->targetName.substr(dot == std::string::npos ? 0 : dot + 1) == word)
            return Lookup(it->targetName);
    }
    return nullptr;
}

void LspSymbolIndex::MergeFrom(const LspSymbolIndex& other)
{
    for (const auto& [name, def] : other.symbols_)
        if (!symbols_.contains(name))
        {
            NoteDisplayName(def);
            symbols_.emplace(name, def);
        }
    for (const auto& [name, info] : other.variables_)
        if (!variables_.contains(name))
            variables_.emplace(name, info);
    functionRanges_.insert(functionRanges_.end(), other.functionRanges_.begin(), other.functionRanges_.end());
    resolvedCalls_.insert(resolvedCalls_.end(), other.resolvedCalls_.begin(), other.resolvedCalls_.end());
    RebuildResolvedCallIndex();
    candidates_.insert(candidates_.end(), other.candidates_.begin(), other.candidates_.end());
}

const SymbolDef* LspSymbolIndex::Lookup(const std::string& name) const
{
    auto it = symbols_.find(name);
    if (it != symbols_.end()) return &it->second;
    auto keys = displayNameKeys_.find(name);
    if (keys == displayNameKeys_.end()) return nullptr;
    for (const auto& key : keys->second)
        if (auto def = symbols_.find(key); def != symbols_.end() && def->second.displayName == name)
            return &def->second;
    return nullptr;
}

const SymbolDef* LookupEnclosingNamespaceMember(
    const LspSymbolIndex* index, std::string fromNamespace, const std::string& memberPath)
{
    if (index == nullptr) return nullptr;
    while (!fromNamespace.empty())
    {
        if (const SymbolDef* symbol = index->Lookup(fromNamespace + "." + memberPath))
            return symbol;
        const size_t dot = fromNamespace.rfind('.');
        if (dot == std::string::npos) break;
        fromNamespace.resize(dot);
    }
    return index->Lookup(memberPath);
}

std::vector<const SymbolDef*> LspSymbolIndex::LookupPrefix(const std::string& prefix) const
{
    std::vector<const SymbolDef*> results;
    for (const auto& [name, def] : symbols_)
    {
        if (name.starts_with(prefix) || def.displayName.starts_with(prefix))
            results.push_back(&def);
    }
    return results;
}

void LspSymbolIndex::Clear()
{
    symbols_.clear();
    displayNameKeys_.clear();
    variables_.clear();
    variableLocations_.clear();
    functionRanges_.clear();
    resolvedCalls_.clear();
    resolvedCallAt_.clear();
    candidates_.clear();
}

std::vector<const FunctionRange*> LspSymbolIndex::FunctionsEnclosing(const std::string& file, int line) const
{
    std::vector<const FunctionRange*> results;
    for (const auto& range : functionRanges_)
        if (range.file == file && line >= range.startLine && line <= range.endLine)
            results.push_back(&range);
    return results;
}

std::vector<const FunctionRange*> LspSymbolIndex::FunctionsIn(const std::string& file) const
{
    std::vector<const FunctionRange*> results;
    for (const auto& range : functionRanges_)
        if (range.file == file)
            results.push_back(&range);
    std::sort(results.begin(), results.end(),
              [](const FunctionRange* a, const FunctionRange* b) {
                  if (a->startLine != b->startLine) return a->startLine < b->startLine;
                  return a->name < b->name;
              });
    return results;
}

void LspSymbolIndex::RegisterCandidate(const UnusedCandidate& cand)
{
    if (cand.name.empty()) return;
    candidates_.push_back(cand);
}

// The type name stays the lookup key; only the shown type spells a keyed import as C++.
std::string LspSymbolIndex::DisplayTypeFor(const std::string& typeName, const std::string& displayTypeName)
{
    if (!displayTypeName.empty()) return cflat_cinterop::ShowCxxImportCollisionKeys(displayTypeName);
    if (typeName.find(cflat_cinterop::kCxxImportCollisionPrefix) == std::string::npos) return {};
    return cflat_cinterop::ShowCxxImportCollisionKeys(typeName);
}

void LspSymbolIndex::RegisterVariable(const std::string& varName, const std::string& typeName)
{
    RegisterVariable(varName, typeName, {});
}

void LspSymbolIndex::RegisterVariable(const std::string& varName, const std::string& typeName,
                                      const std::string& displayTypeName)
{
    if (varName.empty() || typeName.empty()) return;
    // Preserve any previously-recorded location; only update the type.
    auto& info = variables_[varName];
    info.typeName = typeName;
    if (const std::string shown = DisplayTypeFor(typeName, displayTypeName); !shown.empty())
        info.displayTypeName = shown;
}

void LspSymbolIndex::RegisterVariable(const std::string& varName, const std::string& typeName,
                                      const std::string& file, int line, int column,
                                      const std::string& displayTypeName)
{
    if (varName.empty()) return;
    auto& info = variables_[varName];
    if (!typeName.empty()) info.typeName = typeName;
    if (const std::string shown = DisplayTypeFor(typeName, displayTypeName); !shown.empty())
        info.displayTypeName = shown;
    info.file = file;
    info.line = line;
    info.column = column;
    if (!file.empty() && line > 0)
    {
        auto& locations = variableLocations_[varName];
        auto existing = std::find_if(locations.begin(), locations.end(), [&](const VariableInfo& loc) {
            return loc.file == file && loc.line == line && loc.column == column;
        });
        if (existing == locations.end())
            locations.push_back(info);
        else
            *existing = info;
    }
}

const std::string* LspSymbolIndex::LookupVariableType(const std::string& varName) const
{
    auto it = variables_.find(varName);
    if (it == variables_.end() || it->second.typeName.empty()) return nullptr;
    return &it->second.typeName;
}

const VariableInfo* LspSymbolIndex::LookupVariable(const std::string& varName) const
{
    auto it = variables_.find(varName);
    return (it != variables_.end()) ? &it->second : nullptr;
}

const VariableInfo* LspSymbolIndex::LookupVariable(const std::string& varName,
                                                    const std::string& preferredFile) const
{
    if (!preferredFile.empty())
    {
        auto locations = variableLocations_.find(varName);
        if (locations != variableLocations_.end())
            for (auto it = locations->second.rbegin(); it != locations->second.rend(); ++it)
                if (it->file == preferredFile)
                    return &*it;
    }
    return LookupVariable(varName);
}

const VariableInfo* LspSymbolIndex::LookupVariable(const std::string& varName,
                                                    const std::string& preferredFile,
                                                    int queryLine, int scopeStartLine,
                                                    int scopeEndLine) const
{
    auto locations = variableLocations_.find(varName);
    if (locations != variableLocations_.end() && !preferredFile.empty())
    {
        const VariableInfo* nearest = nullptr;
        for (const auto& info : locations->second)
        {
            if (info.file != preferredFile) continue;
            if (scopeStartLine > 0 && (info.line < scopeStartLine || info.line > scopeEndLine))
                continue;
            if (queryLine > 0 && info.line <= queryLine
                && (!nearest || info.line > nearest->line))
                nearest = &info;
        }
        if (nearest) return nearest;
    }
    return LookupVariable(varName, preferredFile);
}

void LspSymbolIndex::MergeVariablesFrom(const LspSymbolIndex& other)
{
    // Union, new-wins: a partial parse truncates registration early, so wholesale
    // replacement would drop variables the cached index legitimately still has.
    for (const auto& [name, info] : other.variables_)
        variables_[name] = info;
    for (const auto& [name, locations] : other.variableLocations_)
    {
        auto& merged = variableLocations_[name];
        for (const auto& info : locations)
        {
            auto existing = std::find_if(merged.begin(), merged.end(), [&](const VariableInfo& loc) {
                return loc.file == info.file && loc.line == info.line && loc.column == info.column;
            });
            if (existing == merged.end()) merged.push_back(info);
            else *existing = info;
        }
    }
}

void LspSymbolIndex::RemapFile(const std::string& fromFile, const std::string& toFile)
{
    for (auto& [name, def] : symbols_)
        if (def.file == fromFile)
            def.file = toFile;
    for (auto& [name, info] : variables_)
        if (info.file == fromFile)
            info.file = toFile;
    for (auto& [name, locations] : variableLocations_)
        for (auto& info : locations)
            if (info.file == fromFile)
                info.file = toFile;
    for (auto& range : functionRanges_)
        if (range.file == fromFile)
            range.file = toFile;
    for (auto& call : resolvedCalls_)
        if (call.file == fromFile)
            call.file = toFile;
    RebuildResolvedCallIndex();
    for (auto& cand : candidates_)
        if (cand.file == fromFile)
            cand.file = toFile;
}
