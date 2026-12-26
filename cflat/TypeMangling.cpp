#include "TypeMangling.h"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <format>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>

struct TypeManglingAccess
{
    static bool IsBuiltinTypeToken(std::string_view base)
    {
        return base == "short" || base == "int" || base == "long"
            || base == "i8" || base == "u8" || base == "i16" || base == "u16"
            || base == "i32" || base == "u32" || base == "i64" || base == "u64"
            || base == "i128" || base == "u128"
            || base == "c8" || base == "c16" || base == "c32" || base == "wchar"
            || base == "float" || base == "double" || base == "longdouble" || base == "bool"
            || base == "char" || base == "string" || base == "void";
    }

    // A builtin or an already registered plain aggregate: it can never be a generic's base name.
    static bool IsKnownNonGeneric(const LLVMBackend& compiler, std::string_view token)
    {
        return IsBuiltinTypeToken(token)
            || compiler.dataStructures.find(std::string(token)) != compiler.dataStructures.end();
    }

    static void RememberArity(const LLVMBackend& compiler, std::string_view mangled,
                              size_t arity)
    {
        std::string_view base = mangled.substr(0, mangled.find('$'));
        if (IsBuiltinTypeToken(base)) return;
        compiler.gts.NoteMangledArityHint(std::string(mangled), arity);
    }

    static const std::vector<std::string>* ValueDefaults(const LLVMBackend& compiler,
                                                        std::string_view base)
    {
        std::string key(base);
        const auto& g = compiler.gts;
        for (const auto* map : { &g.genericStructValueDefaults,
                                 &g.genericInterfaceValueDefaults,
                                 &g.genericFunctionValueDefaults })
        {
            auto it = map->find(key);
            if (it != map->end()) return &it->second;
        }
        return nullptr;
    }

    static std::optional<size_t> KnownMangledArity(const LLVMBackend& compiler,
                                                   std::string_view text, size_t position)
    {
        // Longest hint that prefixes text[position..]: probe each key length present, longest
        // first, instead of scanning every hint.
        const auto& g = compiler.gts;
        const std::string_view remaining = text.substr(position);
        if (g.mangledArityHints.empty()) return std::nullopt;
        if (g.arityHintLengthsFor != g.mangledArityHints.size())
        {
            std::set<size_t, std::greater<size_t>> lengths;
            for (const auto& entry : g.mangledArityHints)
                if (!entry.first.empty()) lengths.insert(entry.first.size());
            g.arityHintLengths.assign(lengths.begin(), lengths.end());
            lengths.clear();
            for (const auto& entry : g.mangledArityHints)
                if (!entry.first.empty() && entry.first.find('$') == std::string::npos)
                    lengths.insert(entry.first.size());
            g.plainArityHintLengths.assign(lengths.begin(), lengths.end());
            g.arityHintLengthsFor = g.mangledArityHints.size();
        }
        // Only a '$'-free hint can prefix a '$'-free name.
        const bool plain = remaining.find('$') == std::string_view::npos;
        for (const size_t length : plain ? g.plainArityHintLengths : g.arityHintLengths)
        {
            if (length > remaining.size()) continue;
            if (auto it = g.mangledArityHints.find(remaining.substr(0, length)); it != g.mangledArityHints.end())
                return it->second;
        }
        return std::nullopt;
    }

    static std::optional<size_t> TupleArity(const LLVMBackend& compiler,
                                             std::string_view text, size_t position)
    {
        size_t bestLength = 0;
        std::optional<size_t> arity;
        for (const auto& [name, args] : compiler.gts.tupleTypeArgs)
        {
            if (name.size() > bestLength && text.substr(position).starts_with(name))
            {
                bestLength = name.size();
                arity = args.size();
            }
        }
        return arity;
    }

    static std::optional<size_t> GenericArity(const LLVMBackend& compiler,
                                              std::string_view base,
                                              std::string_view text, size_t position)
    {
        // A materialized generic function overload carries its selected candidate's arity hint.
        // Prefer that exact spelling before the name-keyed candidate-zero fallback below.
        if (auto selected = KnownMangledArity(compiler, text, position)) return selected;
        std::string key(base);
        if (auto it = compiler.gts.genericStructTypeParams.find(key);
            it != compiler.gts.genericStructTypeParams.end())
            return it->second.size();
        if (auto it = compiler.gts.genericInterfaceTypeParams.find(key);
            it != compiler.gts.genericInterfaceTypeParams.end())
            return it->second.size();
        if (auto it = compiler.gts.tupleTypeArgs.find(key);
            it != compiler.gts.tupleTypeArgs.end())
            return it->second.size();
        if (auto it = compiler.gts.genericFunctionTypeParams.find(key);
            it != compiler.gts.genericFunctionTypeParams.end())
            return it->second.size();
        if (key == "unique" && compiler.gts.coreGenericTemplates.count("unique") != 0)
            return 1;
        return std::nullopt;
    }

    static std::optional<std::pair<std::string, size_t>> NestedGenericPrefix(
        const LLVMBackend& compiler, std::string_view text, size_t position)
    {
        size_t bestLength = 0;
        std::optional<std::pair<std::string, size_t>> result;
        const auto& g = compiler.gts;
        const std::pair<size_t, size_t> sizes{ g.genericStructTypeParams.size(),
                                               g.genericInterfaceTypeParams.size() };
        if (g.nestedGenericKeysFor != sizes)
        {
            g.nestedGenericKeys.clear();
            for (const auto* templates : { &g.genericStructTypeParams, &g.genericInterfaceTypeParams })
                for (const auto& entry : *templates)
                {
                    const size_t dot = entry.first.rfind('.');
                    if (dot != std::string::npos
                        && entry.first.substr(0, dot).find('$') != std::string::npos)
                        g.nestedGenericKeys.push_back(entry.first);
                }
            g.nestedGenericKeysFor = sizes;
        }
        // Struct params win over interface params for the same key, as the old two-map scan did.
        auto paramsOf = [&](const std::string& key) -> const std::vector<std::string>*
        {
            for (const auto* templates : { &g.genericStructTypeParams, &g.genericInterfaceTypeParams })
                if (auto it = templates->find(key); it != templates->end() && !it->second.empty())
                    return &it->second;
            return nullptr;
        };
        for (const auto& key : g.nestedGenericKeys)
        {
            if (key.size() <= bestLength) continue;
            const std::string_view remaining = text.substr(position);
            if (remaining.size() <= key.size() || remaining[key.size()] != '$'
                || !remaining.starts_with(key))
                continue;
            const auto* params = paramsOf(key);
            if (params == nullptr) continue;
            bestLength = key.size();
            result = std::pair<std::string, size_t>{ key, params->size() };
        }
        return result;
    }

    static bool IsNestedAggregateTypeKey(const LLVMBackend& compiler, std::string_view key)
    {
        size_t dot = key.rfind('.');
        while (dot != std::string_view::npos)
        {
            const size_t end = key.find('$', dot);
            const std::string_view token = key.substr(dot,
                end == std::string_view::npos ? std::string_view::npos : end - dot);
            bool prefixMarker = token == ".p" || token == ".v" || token == ".a";
            if (!prefixMarker && token.size() > 2 && token.starts_with(".c"))
            {
                prefixMarker = std::all_of(token.begin() + 2, token.end(),
                    [](char c) { return c >= '0' && c <= '9'; });
            }
            if (!prefixMarker && token.size() > 1 && token.front() == '.')
            {
                const std::string_view digits = token.substr(1);
                prefixMarker = std::all_of(digits.begin(), digits.end(),
                    [](char c) { return c >= '0' && c <= '9'; });
                if (!prefixMarker && digits.size() > 1 && digits.front() == 'n')
                    prefixMarker = std::all_of(digits.begin() + 1, digits.end(),
                        [](char c) { return c >= '0' && c <= '9'; });
            }
            if (!prefixMarker) break;
            if (dot == 0) return false;
            dot = key.rfind('.', dot - 1);
        }
        if (dot == std::string_view::npos
            || key.substr(0, dot).find('$') == std::string_view::npos)
            return false;
        const std::string owner(key.substr(0, dot));
        const std::string name(key);
        if (compiler.dataStructures.count(owner) == 0
            || compiler.IsCxxForeignTypeRegistered(name) || compiler.IsCxxRecord(name))
            return false;
        return compiler.dataStructures.count(name) != 0
            || compiler.gts.genericStructTypeParams.count(name) != 0
            || compiler.gts.genericInterfaceTypeParams.count(name) != 0;
    }

    static bool InlineAggregateTypeInfo(const LLVMBackend& compiler, std::string_view key,
                                        std::string& owner, bool& isUnion)
    {
        const size_t dot = key.rfind('.');
        if (dot == std::string_view::npos) return false;
        const std::string_view segment = key.substr(dot + 1);
        const auto hasSyntheticSuffix = [&](std::string_view prefix)
        {
            return segment.starts_with(prefix) && segment.size() > prefix.size()
                && std::all_of(segment.begin() + prefix.size(), segment.end(),
                    [](char c) { return c >= '0' && c <= '9'; });
        };
        if (!hasSyntheticSuffix("@inline") && !hasSyntheticSuffix("@anon")) return false;
        owner = std::string(key.substr(0, dot));
        const auto parent = compiler.dataStructures.find(owner);
        const auto aggregate = compiler.dataStructures.find(std::string(key));
        if (parent == compiler.dataStructures.end() || aggregate == compiler.dataStructures.end())
            return false;
        const bool isInlineField = std::any_of(parent->second.StructFields.begin(),
            parent->second.StructFields.end(), [&](const LLVMBackend::DeclTypeAndValue& field)
            {
                return field.IsInlineAggregateField && field.TypeName == key;
            });
        if (!isInlineField) return false;
        isUnion = aggregate->second.IsUnion;
        return true;
    }

    static bool IsRegisteredLocalEnum(const LLVMBackend& compiler,
                                      std::string_view name)
    {
        auto it = compiler.enumBackingTypes.find(std::string(name));
        return it != compiler.enumBackingTypes.end()
            && compiler.IsGenericLocalEnumKey(it->first);
    }
};

static std::string MangleGenericInstanceUnchecked(const LLVMBackend& compiler,
                                                  std::string_view base,
                                                  const std::vector<std::string>& args);

namespace
{
std::string CanonicalTypeBase(const LLVMBackend& compiler, std::string_view base)
{
    std::string resolved = compiler.ResolveManglingAlias(std::string(base));
    return CanonicalPrimitiveTypeName(resolved);
}

bool IsDecimalInteger(std::string_view text)
{
    if (text.empty()) return false;
    size_t start = text.front() == '-' ? 1 : 0;
    if (start == text.size()) return false;
    for (size_t i = start; i < text.size(); i++)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}

std::string MangleTypeArgument(const LLVMBackend& compiler, std::string_view typeName);
std::string RemangleTypeSpelling(const LLVMBackend& compiler, const TypeSpelling& spelling);

struct TypeParseCandidate
{
    TypeSpelling spelling;
    size_t position = 0;
};

using TypeParseCandidates = std::vector<TypeParseCandidate>;

/*
 * Candidate lists already parsed at a position of ONE text. Without it, an argument list of
 * unknown arity re-parses the same suffix once per enclosing choice (exponential on deep
 * template names). The parse only reads compiler state, so a position's list is fixed per text.
 */
using TypeParseMemo = std::unordered_map<size_t, TypeParseCandidates>;

const TypeParseCandidates& ParseMangledCandidates(const LLVMBackend& compiler,
                                                  std::string_view text, size_t position,
                                                  TypeParseMemo& memo);

struct TypePrefix
{
    int pointerDepth = 0;
    bool view = false;
    bool alias = false;
    int constDepth = 0;
};

// ".c<N>" = pointee const depth N of a generic type argument.
static bool ParseConstDepthToken(std::string_view token, int& depth)
{
    if (token.size() < 3 || token[0] != '.' || token[1] != 'c') return false;
    int value = 0;
    auto result = std::from_chars(token.data() + 2, token.data() + token.size(), value);
    if (result.ec != std::errc{} || result.ptr != token.data() + token.size() || value <= 0)
        return false;
    depth = value;
    return true;
}

static bool ParseCountToken(std::string_view token, size_t& value)
{
    if (token.size() < 2 || token.front() != '.') return false;
    auto result = std::from_chars(token.data() + 1, token.data() + token.size(), value);
    return result.ec == std::errc{} && result.ptr == token.data() + token.size();
}

static bool ParseTypePrefix(std::string_view text, size_t& position, TypePrefix& prefix)
{
    while (position < text.size() && text[position] == '.')
    {
        size_t separator = text.find('$', position);
        std::string_view token = separator == std::string_view::npos
            ? text.substr(position) : text.substr(position, separator - position);
        if (token == ".p")
            ++prefix.pointerDepth;
        // A view of pointers spells the view FIRST (".v$.p$int" = "int*[]"), so the stars read as
        // the ELEMENT's. The reverse order is not produced by the encoder and never parses.
        else if (token == ".v")
        {
            if (prefix.view || prefix.pointerDepth != 0) return false;
            prefix.view = true;
        }
        else if (token == ".a")
            prefix.alias = true;
        else if (int depth = 0; prefix.constDepth == 0 && !prefix.view && prefix.pointerDepth == 0
                 && ParseConstDepthToken(token, depth))
            prefix.constDepth = depth;
        else
            return false;
        if (separator == std::string_view::npos) return false;
        position = separator + 1;
    }
    return true;
}

static void ApplyTypePrefix(TypeSpelling& spelling, const TypePrefix& prefix)
{
    spelling.alias = spelling.alias || prefix.alias;
    if (prefix.constDepth != 0) spelling.constDepth = prefix.constDepth;
    // With `view` set, pointerDepth counts the ELEMENT's stars ("int*[]"); without it, the
    // type's own stars. The prefix parser rejects any other ordering, so this is a bijection.
    if (prefix.view)
    {
        spelling.view = true;
        spelling.pointerDepth = prefix.pointerDepth;
    }
    else if (prefix.pointerDepth != 0)
    {
        spelling.view = false;
        spelling.pointerDepth += prefix.pointerDepth;
    }
}

static void AddTypeCandidate(TypeSpelling spelling, size_t position,
                             const TypePrefix& prefix, TypeParseCandidates& out)
{
    ApplyTypePrefix(spelling, prefix);
    out.push_back({ std::move(spelling), position });
}

void ParseMangledArguments(const LLVMBackend& compiler, std::string_view text,
                           size_t position, size_t remaining,
                           std::vector<TypeSpelling> args, TypeParseCandidates& out,
                           std::string_view base, const TypePrefix& prefix, TypeParseMemo& memo)
{
    if (remaining == 0)
    {
        TypeSpelling result;
        result.base = std::string(base);
        result.args = std::move(args);
        result.unique = result.base == "unique";
        AddTypeCandidate(std::move(result), position, prefix, out);
        return;
    }

    const auto& candidates = ParseMangledCandidates(compiler, text, position, memo);
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it)
    {
        size_t nextPosition = it->position;
        if (remaining > 1)
        {
            if (nextPosition >= text.size() || text[nextPosition] != '$') continue;
            nextPosition++;
        }
        auto nextArgs = args;
        nextArgs.push_back(it->spelling);
        ParseMangledArguments(compiler, text, nextPosition, remaining - 1,
                              std::move(nextArgs), out, base, prefix, memo);
    }
}

void ParseClosureCandidates(const LLVMBackend& compiler, std::string_view text,
                            size_t start, const TypePrefix& prefix,
                            TypeParseCandidates& out, TypeParseMemo& memo)
{
    size_t baseEnd = text.find('$', start);
    std::string_view base = baseEnd == std::string_view::npos
        ? text.substr(start) : text.substr(start, baseEnd - start);
    bool thin = base == "cfn" || base == "barefn";
    bool bareFunction = base == "barefn";
    if (!thin && base != "fatfn") return;
    if (baseEnd == std::string_view::npos) return;

    size_t countStart = baseEnd + 1;
    size_t countEnd = text.find('$', countStart);
    std::string_view countToken = countEnd == std::string_view::npos
        ? text.substr(countStart) : text.substr(countStart, countEnd - countStart);
    size_t parameterCount = 0;
    if (!ParseCountToken(countToken, parameterCount) || parameterCount > 1024
        || countEnd == std::string_view::npos)
        return;
    size_t position = countEnd + 1;

    struct ClosureCandidate
    {
        std::vector<TypeSpelling> components;
        size_t position = 0;
    };
    std::vector<ClosureCandidate> partials;
    for (const auto& ret : ParseMangledCandidates(compiler, text, position, memo))
        partials.push_back({ { ret.spelling }, ret.position });

    for (size_t i = 0; i < parameterCount; i++)
    {
        std::vector<ClosureCandidate> next;
        for (auto& partial : partials)
        {
            size_t parameterStart = partial.position;
            if (parameterStart >= text.size() || text[parameterStart] != '$') continue;
            parameterStart++;
            size_t moveEnd = text.find('$', parameterStart);
            if (moveEnd != std::string_view::npos
                && text.substr(parameterStart, moveEnd - parameterStart) == ".m")
                parameterStart = moveEnd + 1;
            const auto& candidates = ParseMangledCandidates(compiler, text, parameterStart, memo);
            for (auto it = candidates.rbegin(); it != candidates.rend(); ++it)
            {
                auto components = partial.components;
                bool isMove = moveEnd != std::string_view::npos
                    && text.substr(partial.position + 1, moveEnd - partial.position - 1) == ".m";
                TypeSpelling parameter = it->spelling;
                parameter.move = isMove;
                components.push_back(std::move(parameter));
                next.push_back({ std::move(components), it->position });
            }
        }
        partials = std::move(next);
    }

    for (auto& partial : partials)
    {
        TypeSpelling closure;
        closure.base = thin ? "function" : "Lambda";
        closure.closure = true;
        closure.thinClosure = thin;
        closure.bareFunction = bareFunction;
        closure.args = std::move(partial.components);
        AddTypeCandidate(std::move(closure), partial.position, prefix, out);
    }
}

TypeParseCandidates ComputeMangledCandidates(const LLVMBackend& compiler,
                                             std::string_view text, size_t position,
                                             TypeParseMemo& memo)
{
    TypeParseCandidates out;
    if (position >= text.size()) return out;

    size_t firstEnd = text.find('$', position);
    std::string_view firstToken = firstEnd == std::string_view::npos
        ? text.substr(position) : text.substr(position, firstEnd - position);
    int constToken = 0;
    if (firstToken.size() > 1 && firstToken.front() == '.'
        && firstToken != ".p" && firstToken != ".v" && firstToken != ".a"
        && !ParseConstDepthToken(firstToken, constToken))
    {
        if (firstToken == ".p" || firstToken == ".v" || firstToken == ".a") return out;
        TypeSpelling value;
        if (firstToken[1] == 'n')
        {
            if (firstToken.size() < 3) return out;
            for (size_t i = 2; i < firstToken.size(); i++)
                if (firstToken[i] < '0' || firstToken[i] > '9') return out;
            value.base = "-" + std::string(firstToken.substr(2));
        }
        else
        {
            for (size_t i = 1; i < firstToken.size(); i++)
                if (firstToken[i] < '0' || firstToken[i] > '9') return out;
            value.base = std::string(firstToken.substr(1));
        }
        value.value = true;
        out.push_back({ std::move(value), firstEnd == std::string_view::npos
            ? text.size() : firstEnd });
        return out;
    }

    size_t basePosition = position;
    TypePrefix prefix;
    if (!ParseTypePrefix(text, basePosition, prefix)) return out;
    if (basePosition >= text.size()) return out;

    if (auto nested = TypeManglingAccess::NestedGenericPrefix(compiler, text, basePosition))
    {
        std::vector<TypeSpelling> args;
        ParseMangledArguments(compiler, text, basePosition + nested->first.size() + 1,
                              nested->second, std::move(args), out, nested->first, prefix, memo);
        if (!out.empty()) return out;
    }

    if (TypeManglingAccess::IsNestedAggregateTypeKey(compiler, text.substr(basePosition)))
    {
        TypeSpelling nested;
        nested.base = std::string(text.substr(basePosition));
        AddTypeCandidate(std::move(nested), text.size(), prefix, out);
        return out;
    }

    ParseClosureCandidates(compiler, text, basePosition, prefix, out, memo);
    if (!out.empty()) return out;

    size_t separator = text.find('$', basePosition);
    std::string_view token = separator == std::string_view::npos
        ? text.substr(basePosition) : text.substr(basePosition, separator - basePosition);
    if (token.empty()) return out;
    if (token.front() == '.' || token.find_first_of("*[]") != std::string_view::npos) return out;

    TypeSpelling simple;
    simple.base = CanonicalPrimitiveTypeName(token);
    auto arity = TypeManglingAccess::GenericArity(compiler, token, text, basePosition);
    if (!arity && token == "tuple")
        arity = TypeManglingAccess::TupleArity(compiler, text, position);
    if (arity)
    {
        std::vector<TypeSpelling> args;
        if (separator == std::string_view::npos) return out;
        ParseMangledArguments(compiler, text, separator + 1, *arity,
                              std::move(args), out, simple.base, prefix, memo);
        return out;
    }

    // A registered local enum key contains its owning function's `$` separators, so it is
    // an atomic type name even though generic arguments use `$` as their delimiter.
    if (separator != std::string_view::npos)
    {
        size_t candidateEnd = text.find('$', separator + 1);
        while (candidateEnd != std::string_view::npos)
        {
            const std::string_view candidate = text.substr(basePosition,
                                                           candidateEnd - basePosition);
            if (TypeManglingAccess::IsRegisteredLocalEnum(compiler, candidate))
            {
                TypeSpelling localEnum;
                localEnum.base = std::string(candidate);
                AddTypeCandidate(std::move(localEnum), candidateEnd, prefix, out);
            }
            candidateEnd = text.find('$', candidateEnd + 1);
        }
        const std::string_view candidate = text.substr(basePosition);
        if (TypeManglingAccess::IsRegisteredLocalEnum(compiler, candidate))
        {
            TypeSpelling localEnum;
            localEnum.base = std::string(candidate);
            AddTypeCandidate(std::move(localEnum), text.size(), prefix, out);
        }
    }

    // Before templates are registered, a producer can still name a generic.
    // Preserve reversible parses until its arity becomes available. A known plain type is excluded:
    // each one multiplies the candidates of every enclosing argument list.
    if (separator != std::string_view::npos && separator + 1 < text.size()
        && text[separator + 1] != '.' && !TypeManglingAccess::IsKnownNonGeneric(compiler, token))
    {
        std::vector<TypeSpelling> args;
        ParseMangledArguments(compiler, text, separator + 1, 1,
                              std::move(args), out, simple.base, prefix, memo);
    }
    if (separator == std::string_view::npos)
        AddTypeCandidate(std::move(simple), text.size(), prefix, out);
    else
        AddTypeCandidate(std::move(simple), separator, prefix, out);
    return out;
}

// Every nested parse starts strictly after `position`, so filling the memo never recurses into
// the entry being computed; unordered_map keeps references to earlier entries valid.
const TypeParseCandidates& ParseMangledCandidates(const LLVMBackend& compiler,
                                                  std::string_view text, size_t position,
                                                  TypeParseMemo& memo)
{
    if (auto it = memo.find(position); it != memo.end()) return it->second;
    TypeParseCandidates candidates = ComputeMangledCandidates(compiler, text, position, memo);
    return memo.emplace(position, std::move(candidates)).first->second;
}

std::string MangleTypeArgument(const LLVMBackend& compiler, std::string_view typeName)
{
    if (IsDecimalInteger(typeName))
        return typeName.front() == '-'
            ? ".n" + std::string(typeName.substr(1)) : "." + std::string(typeName);

    // Pointee const rides as a prefix token after the alias marker: ".a$.c1$.p$int".
    std::string plain;
    int constDepth = 0;
    if (!typeName.starts_with(".") && SplitConstTypeArgument(typeName, plain, constDepth))
        {
            std::string inner = MangleTypeArgument(compiler, plain);
            const size_t at = inner.starts_with(".a$") ? 3 : 0;
            return inner.insert(at, ".c" + std::to_string(constDepth) + "$");
        }

    // Already encoded nested types are reparsed so primitive aliases inside them
    // are canonicalized as well.
    if (typeName.find('$') != std::string_view::npos)
    {
        TypeSpelling spelling;
        if (DemangleType(compiler, typeName, spelling))
            return RemangleTypeSpelling(compiler, spelling);
    }

    std::string result;
    size_t start = 0;
    if (typeName.starts_with("alias "))
    {
        result = ".a$";
        start = 6;
    }

    std::string decorations;
    size_t baseEnd = start;
    while (baseEnd < typeName.size() && typeName[baseEnd] != '*' && typeName[baseEnd] != '[')
        baseEnd++;
    // In "int*[]" the stars decorate the ELEMENT, so the view code is emitted FIRST and the
    // stars follow it - that is the order the prefix parser reads back.
    int stars = 0;
    bool view = false;
    for (size_t i = baseEnd; i < typeName.size(); i++)
    {
        if (typeName[i] == '*')
            stars++;
        else if (typeName[i] == '[' && i + 1 < typeName.size() && typeName[i + 1] == ']')
        {
            view = true;
            i++;
        }
        else
            decorations += typeName[i];
    }
    std::string codes = view ? ".v$" : "";
    for (int i = 0; i < stars; i++) codes += ".p$";
    return result + codes + decorations
         + CanonicalTypeBase(compiler, typeName.substr(start, baseEnd - start));
}

// Pointee const depth of a function-type component for its ".c<N>$" marker: the contiguous
// levels from the innermost pointee (the only masks a whole-word spelling produces).
static int FunctionComponentConstDepth(int64_t constMask, bool pointer, int pointerDepth)
{
    if (constMask <= 0 || !pointer) return 0;
    const int depth = std::max(pointerDepth, 1);
    int levels = 0;
    while (levels < depth && ((constMask >> levels) & 1) != 0) ++levels;
    return levels;
}

std::string MangleFunctionComponent(const LLVMBackend& compiler, std::string_view name,
                                    bool pointer, int pointerDepth, bool alias = false,
                                    int64_t constMask = -1, bool isArrayView = false)
{
    LLVMBackend::TypeAndValue component;
    component.TypeName = name.empty() ? "void" : MangleTypeArgument(compiler, name);
    component.Pointer = pointer || isArrayView;
    component.IsArrayView = isArrayView;
    component.ElemPointer = component.Pointer && pointerDepth >= 2;
    component.PointerDepth = pointer ? std::max(pointerDepth, 1) : 0;
    if (isArrayView) component.PointerDepth = std::max(pointerDepth, 1);
    component.IsAlias = alias;
    std::string mangled = MangleType(compiler, component);
    // Pointee const is part of a function type's identity: ".c1$.p$char" for `(const char)*`.
    if (const int constDepth = FunctionComponentConstDepth(constMask, pointer, pointerDepth); constDepth > 0)
        mangled.insert(mangled.starts_with(".a$") ? 3 : 0, ".c" + std::to_string(constDepth) + "$");
    return mangled;
}

std::string MangleFunctionType(const LLVMBackend& compiler,
                               const LLVMBackend::TypeAndValue& type)
{
    std::string result;
    if (type.IsArrayView)
    {
        result = ".v$";
        if (type.ElemPointer) result += ".p$";  // a view OF pointers keeps the element's star
    }
    else if (type.Pointer)
        for (int i = 0; i < std::max(type.ValuePointerDepth(), 1); i++) result += ".p$";
    result += type.IsThinFnPtr() ? "cfn" : "fatfn";
    result += "$." + std::to_string(type.Rare.get().FuncPtrParams.size()) + "$"
    + MangleFunctionComponent(compiler, type.Rare.get().FuncPtrReturnTypeName,
                                     type.FuncPtrReturnPointer,
                                     type.FuncPtrReturnPointerDepth,
                                     type.FuncPtrReturnAlias, type.FuncPtrReturnConstMask);
    for (const auto& param : type.Rare.get().FuncPtrParams)
    {
        result += "$";
        if (param.IsMove) result += ".m$";
        result += MangleFunctionComponent(compiler, param.TypeName,
                                          param.Pointer, param.PointerDepth, param.IsAlias, param.ConstMask,
                                          param.IsArrayView);
    }
#ifndef NDEBUG
    TypeSpelling spelling;
    assert(DemangleType(compiler, result, spelling));
#endif
    return result;
}

static std::string GenericLocalEnumDisplayName(const LLVMBackend& compiler,
                                               const std::string& spelling)
{
    if (std::string unnamed = compiler.CxxUnnamedEnumDisplayName(spelling); !unnamed.empty())
        return unnamed;
    const std::string enumKey = compiler.ResolveEnumTypeName(spelling);
    if (enumKey != spelling || !compiler.IsGenericLocalEnumKey(enumKey)) return {};
    const size_t dot = enumKey.rfind('.');
    return dot == std::string::npos ? enumKey : enumKey.substr(dot + 1);
}

std::string PrintTypeSpelling(const LLVMBackend& compiler, const TypeSpelling& spelling);

static bool InlineAggregateOwnerKey(const LLVMBackend& compiler, const std::string& key,
                                    std::string& owner)
{
    bool isUnion = false;
    return TypeManglingAccess::InlineAggregateTypeInfo(compiler, key, owner, isUnion);
}

static bool SpellInlineAggregateType(const LLVMBackend& compiler, const std::string& key,
                                    std::string& display)
{
    std::string owner;
    bool isUnion = false;
    if (!TypeManglingAccess::InlineAggregateTypeInfo(compiler, key, owner, isUnion)) return false;

    std::string enclosing = owner;
    std::string parent;
    while (InlineAggregateOwnerKey(compiler, enclosing, parent)) enclosing = parent;

    TypeSpelling ownerSpelling;
    const std::string ownerName = DemangleType(compiler, enclosing, ownerSpelling)
        ? PrintTypeSpelling(compiler, ownerSpelling) : enclosing;
    display = std::string("anonymous ") + (isUnion ? "union" : "struct")
        + " in '" + ownerName + "'";
    return true;
}

static std::string SpellNestedTypeBase(const LLVMBackend& compiler, const std::string& base)
{
    std::string inlineDisplay;
    if (SpellInlineAggregateType(compiler, base, inlineDisplay)) return inlineDisplay;
    // A named type declared inside an anonymous member is spelled through the named owner: 'S.In'.
    if (const size_t leafDot = base.rfind('.'); leafDot != std::string::npos)
    {
        std::string owner = base.substr(0, leafDot);
        std::string namedOwner;
        bool climbed = false;
        while (InlineAggregateOwnerKey(compiler, owner, namedOwner)) { owner = namedOwner; climbed = true; }
        if (climbed) return SpellNestedTypeBase(compiler, owner + base.substr(leafDot));
    }
    if (!TypeManglingAccess::IsNestedAggregateTypeKey(compiler, base)) return base;
    const size_t dot = base.rfind('.');
    if (dot == std::string::npos) return base;
    const std::string parent = base.substr(0, dot);
    TypeSpelling parentSpelling;
    const std::string parentName = DemangleType(compiler, parent, parentSpelling)
        ? PrintTypeSpelling(compiler, parentSpelling) : parent;
    return parentName + "." + base.substr(dot + 1);
}

std::string PrintTypeSpelling(const LLVMBackend& compiler, const TypeSpelling& spelling)
{
    if (spelling.closure)
    {
        std::string result = spelling.bareFunction ? "" :
            spelling.thinClosure ? "function<" : "Lambda<";
        if (!spelling.args.empty())
        {
            result += PrintTypeSpelling(compiler, spelling.args.front()) + "(";
            for (size_t i = 1; i < spelling.args.size(); i++)
            {
                if (i != 1) result += ", ";
                if (spelling.args[i].move) result += "move ";
                result += PrintTypeSpelling(compiler, spelling.args[i]);
            }
            result += spelling.bareFunction ? ")" : ")>";
        }
        else
            result += spelling.bareFunction ? ")" : ")>";
        result += std::string(std::max(spelling.pointerDepth, 0), '*');
        if (spelling.view) result += "[]";
        return result;
    }
    if (spelling.encodedName == "__c_fn_ptr") return "<c_fn_ptr>";
    if (spelling.encodedName == "__closure_fat_ptr") return "<closure_fat_ptr>";
    if (spelling.value) return spelling.base;

    std::string result = spelling.alias ? "alias " : "";
    const std::string localEnum = GenericLocalEnumDisplayName(compiler, spelling.base);
    const std::string nestedBase = SpellNestedTypeBase(compiler, spelling.base);
    const std::string& base = localEnum.empty() ? nestedBase : localEnum;
    result += base == "longdouble" ? "long double" : base;
    // std.function's argument is a FUNCTION TYPE (`std.function<int(int)>`), encoded as a thin
    // callable: print the signature itself, not a nested `function<...>`.
    if (spelling.base == "std.function" && spelling.args.size() == 1
        && spelling.args.front().closure && spelling.args.front().thinClosure
        && spelling.args.front().pointerDepth <= 0 && !spelling.args.front().view)
    {
        const std::string callable = PrintTypeSpelling(compiler, spelling.args.front());
        result += spelling.args.front().bareFunction
            ? "<" + callable + ">"
            : callable.substr(std::string("function").size());
    }
    else if (!spelling.args.empty())
    {
        result += "<";
        for (size_t i = 0; i < spelling.args.size(); i++)
        {
            if (i != 0) result += ", ";
            result += PrintTypeSpelling(compiler, spelling.args[i]);
        }
        result += ">";
    }
    // Stars bind to the ELEMENT of a view ("int*[]"), so they print before the brackets.
    result += std::string(std::max(spelling.pointerDepth, 0), '*');
    if (spelling.view) result += "[]";
    if (spelling.constDepth > 0)
    {
        // Pointee const prints whole-word: "(const int)*", "(const int*)*", "(const int)[]".
        const bool hasAlias = spelling.alias;
        std::string plain = hasAlias ? result.substr(6) : result;
        result = (hasAlias ? "alias " : "") + JoinConstTypeArgument(plain, spelling.constDepth);
    }
    return result;
}

std::string RemangleTypeSpelling(const LLVMBackend& compiler, const TypeSpelling& spelling)
{
    // Encoded carriers keep the alias marker so alias and by-value closures stay distinct keys.
    std::string result;
    if (spelling.alias) result += ".a$";
    if (spelling.constDepth > 0) result += ".c" + std::to_string(spelling.constDepth) + "$";
    if (!spelling.encodedName.empty()) return result + spelling.encodedName;
    // The view code comes first, then the ELEMENT's stars: "int*[]" -> ".v$.p$int".
    if (spelling.view) result += ".v$";
    for (int i = 0; i < std::max(spelling.pointerDepth, 0); i++) result += ".p$";
    if (spelling.value)
        return IsDecimalInteger(spelling.base) && spelling.base.front() == '-'
            ? result + ".n" + spelling.base.substr(1) : result + "." + spelling.base;
    if (spelling.closure)
    {
        result += spelling.bareFunction ? "barefn"
            : spelling.thinClosure ? "cfn" : "fatfn";
        size_t parameterCount = spelling.args.empty() ? 0 : spelling.args.size() - 1;
        result += "$." + std::to_string(parameterCount);
        if (!spelling.args.empty())
        {
            result += "$" + RemangleTypeSpelling(compiler, spelling.args.front());
            for (size_t i = 1; i < spelling.args.size(); i++)
            {
                result += "$";
                if (spelling.args[i].move) result += ".m$";
                result += RemangleTypeSpelling(compiler, spelling.args[i]);
            }
        }
        return result;
    }
    result += CanonicalTypeBase(compiler, spelling.base);
    for (const auto& arg : spelling.args)
        result += "$" + RemangleTypeSpelling(compiler, arg);
    return result;
}

std::string MangleTypeFromSpelling(const LLVMBackend& compiler, const TypeSpelling& spelling)
{
    return RemangleTypeSpelling(compiler, spelling);
}
}

std::string_view MangledBase(std::string_view mangled)
{
    size_t position = 0;
    while (position < mangled.size() && mangled[position] == '.')
    {
        size_t separator = mangled.find('$', position);
        if (separator == std::string_view::npos) return {};
        position = separator + 1;
    }
    size_t separator = mangled.find('$', position);
    return separator == std::string_view::npos
        ? mangled.substr(position) : mangled.substr(position, separator - position);
}

bool IsThinMangledClosure(std::string_view mangled)
{
    return MangledBase(mangled) == "cfn";
}

static std::string MangleGenericInstanceUnchecked(const LLVMBackend& compiler,
                                                  std::string_view base,
                                                  const std::vector<std::string>& args)
{
    std::string result = CanonicalTypeBase(compiler, base);
    for (const auto& arg : args)
        result += "$" + MangleTypeArgument(compiler, arg);
    return result;
}

// Canonical form of a generic instance name: a TRAILING value argument that is spelled
// exactly as its declared default is dropped, so `unique<T>` and `unique<T, 0>` are one
// instantiation with one mangled name. Only value parameters carry defaults, and only
// trailing ones, so this never touches a type argument.
const std::vector<std::string>* GenericValueDefaultsFor(const LLVMBackend& compiler,
                                                        std::string_view base)
{
    return TypeManglingAccess::ValueDefaults(compiler, base);
}

static void StripDefaultedTrailingArgs(const LLVMBackend& compiler, std::string_view base,
                                       std::vector<std::string>& args)
{
    const auto* defaults = GenericValueDefaultsFor(compiler, base);
    if (defaults == nullptr) return;
    while (!args.empty() && args.size() <= defaults->size()
           && !(*defaults)[args.size() - 1].empty()
           && args.back() == (*defaults)[args.size() - 1])
        args.pop_back();
}

std::string MangleGenericInstance(const LLVMBackend& compiler, std::string_view base,
                                  const std::vector<std::string>& spelledArgs)
{
    std::vector<std::string> args = spelledArgs;
    StripDefaultedTrailingArgs(compiler, base, args);
    std::string result = MangleGenericInstanceUnchecked(compiler, base, args);
    if (!args.empty())
        TypeManglingAccess::RememberArity(compiler, result, args.size());
#ifndef NDEBUG
    if (!args.empty())
    {
        TypeSpelling spelling;
        assert(DemangleType(compiler, result, spelling));
        std::vector<std::string> demangledArgs;
        demangledArgs.reserve(spelling.args.size());
        for (const auto& arg : spelling.args)
            demangledArgs.push_back(MangleTypeFromSpelling(compiler, arg));
        assert(MangleGenericInstanceUnchecked(compiler, spelling.base, demangledArgs) == result);
    }
#endif
    return result;
}

std::string MangleClosureType(const LLVMBackend& compiler, bool isThin,
                              const std::string& ret, int retDepth,
                              const std::vector<std::pair<std::string, int>>& params,
                              int64_t retConstMask, const std::vector<int64_t>* paramConstMasks,
                              const std::vector<bool>* paramArrayViews,
                              const std::vector<bool>* paramAliases,
                              bool retAlias)
{
    std::string result = isThin ? "cfn$." : "fatfn$.";
    result += std::to_string(params.size()) + "$"
           + MangleFunctionComponent(compiler, ret, retDepth > 0, retDepth, retAlias, retConstMask);
    for (size_t i = 0; i < params.size(); i++)
        result += "$" + MangleFunctionComponent(compiler, params[i].first, params[i].second > 0,
            params[i].second,
            paramAliases != nullptr && i < paramAliases->size() && (*paramAliases)[i],
            paramConstMasks != nullptr && i < paramConstMasks->size() ? (*paramConstMasks)[i] : -1,
            paramArrayViews != nullptr && i < paramArrayViews->size() && (*paramArrayViews)[i]);
#ifndef NDEBUG
    TypeSpelling spelling;
    assert(DemangleType(compiler, result, spelling));
#endif
    return result;
}

std::string MangleType(const LLVMBackend& compiler,
                       const LLVMBackend::TypeAndValue& type)
{
    if (type.IsFunctionPointer) return MangleFunctionType(compiler, type);

    TypeSpelling spelling;
    if (!DemangleType(compiler, type.TypeName, spelling))
    {
        spelling.base = CanonicalTypeBase(compiler, type.TypeName);
    }
    spelling.alias = spelling.alias || type.IsAlias;
    if (type.IsArrayView)
    {
        // On a view, pointerDepth is the ELEMENT's depth: `int*[]` keys apart from `int[]`.
        spelling.view = true;
        spelling.pointerDepth = type.ElementPointerDepth();
    }
    else if (type.Pointer)
        spelling.pointerDepth = type.ValuePointerDepth();
    return MangleTypeFromSpelling(compiler, std::move(spelling));
}

std::string MangleType(const LLVMBackend& compiler, const TypeSpelling& spelling)
{
    return MangleTypeFromSpelling(compiler, spelling);
}

bool DemangleType(const LLVMBackend& compiler, std::string_view mangled, TypeSpelling& out)
{
    out = {};
    if (mangled.empty()) return false;
    if (mangled == "__c_fn_ptr" || mangled == "__closure_fat_ptr")
    {
        out.base = std::string(mangled.substr(2));
        out.encodedName = std::string(mangled);
        return true;
    }

    // A plain name parses to at most one candidate: every other form needs a '$' or a leading '.'.
    if (mangled.front() != '.' && mangled.find('$') == std::string_view::npos)
    {
        if (mangled.find_first_of("*[]") != std::string_view::npos
            || TypeManglingAccess::GenericArity(compiler, mangled, mangled, 0)
            || (mangled == "tuple" && TypeManglingAccess::TupleArity(compiler, mangled, 0)))
            return false;
        out.base = CanonicalPrimitiveTypeName(mangled);
        return true;
    }

    // The root list is never asked for again: compute it unmemoized and move the winner out.
    TypeParseMemo memo;
    for (auto& candidate : ComputeMangledCandidates(compiler, mangled, 0, memo))
    {
        if (candidate.position == mangled.size())
        {
            out = std::move(candidate.spelling);
            return true;
        }
    }
    return false;
}

std::string MangledGenericArgument(const LLVMBackend& compiler, std::string_view mangled,
                                   size_t index)
{
    TypeSpelling spelling;
    if (!DemangleType(compiler, mangled, spelling) || index >= spelling.args.size())
        return {};
    return MangleTypeFromSpelling(compiler, spelling.args[index]);
}

void RememberMangledArity(const LLVMBackend& compiler, std::string_view mangled, size_t arity)
{
    TypeManglingAccess::RememberArity(compiler, mangled, arity);
}

std::string SpellNestedOwnerKey(const LLVMBackend& compiler, std::string_view key)
{
    // A '$'-free leaf is peeled only when its prefix is a registered C++ record that
    // demangles: a dotted template argument ('tp.TT$ns.X') must stay whole.
    size_t dot = key.rfind('.');
    while (dot != std::string_view::npos && dot > 0)
    {
        const std::string prefix(key.substr(0, dot));
        if (key.substr(dot).find('$') == std::string_view::npos && compiler.IsCxxRecord(prefix))
        {
            TypeSpelling prefixSpelling;
            if (DemangleType(compiler, prefix, prefixSpelling))
                return SpellNestedOwnerKey(compiler, prefix) + std::string(key.substr(dot));
        }
        dot = key.rfind('.', dot - 1);
    }
    TypeSpelling spelling;
    if (DemangleType(compiler, key, spelling)) return PrintTypeSpelling(compiler, spelling);
    return std::string(key);
}

std::string SpellType(const LLVMBackend& compiler,
                      const LLVMBackend::TypeAndValue& type)
{
    auto aliasArraySuffix = [&]()
    {
        std::string suffix;
        if (type.AliasArraySize > 0)
            suffix += "[" + std::to_string(type.AliasArraySize) + "]";
        for (uint64_t dimension : type.Rare.get().AliasInnerDims)
            suffix += "[" + std::to_string(dimension) + "]";
        return suffix;
    };
    std::string localEnum = GenericLocalEnumDisplayName(compiler, type.TypeName);
    if (!localEnum.empty())
    {
        if (type.IsArrayView) return localEnum + aliasArraySuffix() + "[]";
        if (type.Pointer) return localEnum + std::string(type.ValuePointerDepth(), '*');
        return localEnum;
    }
    TypeSpelling spelling;
    if (!DemangleType(compiler, type.TypeName, spelling))
        return type.TypeName;
    if (type.IsArrayView)
    {
        // Element stars print inside the brackets-free part: `int*[]`, not `int[]`.
        spelling.view = true;
        spelling.pointerDepth = type.ElementPointerDepth();
    }
    else if (type.Pointer)
        spelling.pointerDepth = type.ValuePointerDepth();
    std::string result = PrintTypeSpelling(compiler, spelling);
    if (type.IsArrayView && type.AliasArraySize > 0)
        if (size_t view = result.rfind("[]"); view != std::string::npos)
            result.insert(view, aliasArraySuffix());
    return result;
}

std::string SpellTypeForSymbolDump(const LLVMBackend& compiler,
                                   const LLVMBackend::TypeAndValue& type)
{
    auto spell = [&](const LLVMBackend::TypeAndValue& value) {
        const bool hasFunctionSignature = value.IsFunctionPointer
            && !value.Rare.get().FuncPtrReturnTypeName.empty();
        if (!hasFunctionSignature) return SpellType(compiler, value);
        std::string result = (value.IsThinFnPtr() ? "function<" : "Lambda<")
            + compiler.FuncPtrSpellingOf(value) + ">";
        // Same star rule as SpellType: a view prints only its element stars before `[]`.
        if (value.IsArrayView)
            result += std::string(value.ElemPointer ? "*" : "") + "[]";
        else if (value.Pointer)
            result += std::string(std::max(value.ValuePointerDepth(), 1), '*');
        return result;
    };
    std::string spelling = spell(type);
    const int depth = type.IsArrayView ? type.ElementPointerDepth() : type.ValuePointerDepth();
    const uint32_t mask = type.ConstMask;
    int constLevel = -1;
    for (int i = 0; i < 32 && i <= depth; ++i)
    {
        if ((mask & LLVMBackend::TypeAndValue::ConstBitAt(i)) == 0) break;
        constLevel = i;
    }
    if (constLevel < 0) return spelling;
    if (constLevel == depth) return "const " + spelling;

    auto inner = type;
    if (type.IsArrayView)
        inner.ElemPointer = constLevel > 0;
    else
    {
        inner.Pointer = constLevel > 0;
        inner.ElemPointer = constLevel >= 2;
        inner.PointerDepth = constLevel;
    }
    return "(const " + spell(inner) + ")"
        + std::string(static_cast<size_t>(depth - constLevel), '*');
}

std::string DisplayTypeNameForDiagnostic(std::string_view typeName)
{
    if (typeName == "__cflat_brace_arg") return "initializer list";
    return std::string(typeName);
}

std::string SpellDiagnosticType(const LLVMBackend& compiler,
                                const LLVMBackend::TypeAndValue& type)
{
    const std::string displayName = DisplayTypeNameForDiagnostic(type.TypeName);
    if (displayName != type.TypeName) return displayName;
    return type.Rare.get().DiagnosticTypeName.empty() ? SpellType(compiler, type)
                                          : type.Rare.get().DiagnosticTypeName;
}

std::string MangleFunctionSymbol(const LLVMBackend& compiler, std::string_view name,
                                 const LLVMBackend::TypeAndValue& returnType,
                                 const std::vector<LLVMBackend::TypeAndValue>& parameters,
                                 bool varargs)
{
    std::string result = "_" + std::string(name) + "$" + MangleType(compiler, returnType)
                       + "$." + std::to_string(parameters.size());
    for (const auto& parameter : parameters)
    {
        result += "$";
        if (parameter.IsMove) result += ".m$";
        result += MangleType(compiler, parameter);
    }
    if (varargs) result += "$.va";
    return result;
}

std::string MangleFunctionSymbol(const LLVMBackend& compiler,
                                 const FunctionSymbolSpelling& spelling)
{
    std::string result = "_" + spelling.name + "$"
                       + RemangleTypeSpelling(compiler, spelling.returnType) + "$"
                       + "." + std::to_string(spelling.parameters.size());
    for (size_t i = 0; i < spelling.parameters.size(); i++)
    {
        result += "$";
        if (i < spelling.move.size() && spelling.move[i]) result += ".m$";
        result += RemangleTypeSpelling(compiler, spelling.parameters[i]);
    }
    if (spelling.varargs) result += "$.va";
    return result;
}

bool DemangleFunctionSymbol(const LLVMBackend& compiler, std::string_view symbol,
                            FunctionSymbolSpelling& out)
{
    out = {};
    if (symbol.size() < 3 || symbol.front() != '_') return false;
    size_t nameEnd = symbol.find('$', 1);
    if (nameEnd == std::string_view::npos) return false;
    TypeParseMemo memo;
    for (; nameEnd != std::string_view::npos;
         nameEnd = symbol.find('$', nameEnd + 1))
    {
        std::string candidateName(symbol.substr(1, nameEnd - 1));
        for (const auto& ret : ParseMangledCandidates(compiler, symbol, nameEnd + 1, memo))
        {
            if (ret.position >= symbol.size() || symbol[ret.position] != '$') continue;
            size_t countStart = ret.position + 1;
            size_t countEnd = symbol.find('$', countStart);
            std::string_view countToken = countEnd == std::string_view::npos
                ? symbol.substr(countStart) : symbol.substr(countStart, countEnd - countStart);
            size_t parameterCount = 0;
            if (!ParseCountToken(countToken, parameterCount) || parameterCount > 1024) continue;

            FunctionSymbolSpelling candidate;
            candidate.name = candidateName;
            candidate.returnType = ret.spelling;
            std::vector<TypeSpelling> params;
            std::vector<bool> moves;
            std::function<bool(size_t, size_t)> parseParams =
                [&](size_t index, size_t position) {
                    if (index == parameterCount)
                    {
                        if (position == symbol.size())
                        {
                            candidate.parameters = std::move(params);
                            candidate.move = std::move(moves);
                            return true;
                        }
                        if (symbol.substr(position) == "$.va")
                        {
                            candidate.parameters = std::move(params);
                            candidate.move = std::move(moves);
                            candidate.varargs = true;
                            return true;
                        }
                        return false;
                    }
                    if (position >= symbol.size() || symbol[position] != '$') return false;
                    size_t parameterStart = position + 1;
                    bool isMove = false;
                    size_t moveEnd = symbol.find('$', parameterStart);
                    if (moveEnd != std::string_view::npos
                        && symbol.substr(parameterStart, moveEnd - parameterStart) == ".m")
                    {
                        isMove = true;
                        parameterStart = moveEnd + 1;
                    }
                    for (const auto& param : ParseMangledCandidates(compiler, symbol, parameterStart,
                                                                    memo))
                    {
                        params.push_back(param.spelling);
                        moves.push_back(isMove);
                        if (parseParams(index + 1, param.position)) return true;
                        params.pop_back();
                        moves.pop_back();
                    }
                    return false;
                };
            size_t parameterPosition = countEnd == std::string_view::npos ? symbol.size() : countEnd;
            if (parseParams(0, parameterPosition))
            {
                out = std::move(candidate);
                return true;
            }
        }
    }
    return false;
}

std::string_view StripConstTwinSuffix(std::string_view name)
{
    if (name.ends_with(ConstTwinSymbolSuffix))
        name.remove_suffix(ConstTwinSymbolSuffix.size());
    return name;
}

std::string SpellFunctionSymbol(const LLVMBackend& compiler, std::string_view symbol)
{
    FunctionSymbolSpelling spelling;
    if (!DemangleFunctionSymbol(compiler, symbol, spelling))
    {
        TypeSpelling type;
        if (DemangleType(compiler, symbol, type))
            return PrintTypeSpelling(compiler, type);
        return std::string(symbol);
    }
    const std::string_view base = StripConstTwinSuffix(spelling.name);
    std::string result = std::string(base) + "(";
    for (size_t i = 0; i < spelling.parameters.size(); i++)
    {
        if (i != 0) result += ", ";
        if (i < spelling.move.size() && spelling.move[i]) result += "move ";
        result += PrintTypeSpelling(compiler, spelling.parameters[i]);
    }
    result += ")";
    return base.size() != spelling.name.size() ? result + " const" : result;
}

// A C++ class-template static member is keyed `Owner$args.member`: the owner goes through
// SpellType and the member is appended, so the brackets stay around the template arguments.
std::string SpellQualifiedFunctionName(const LLVMBackend& compiler, std::string_view symbol)
{
    // A static member of a nested class in a C++ template instance ('tp.TT$int.In.h'): the
    // owner is spelled record by record, never as one arity-driven key ('tp.TT<int.In>').
    if (const size_t split = symbol.rfind('.'); split != std::string_view::npos && split > 0)
    {
        const std::string owner(symbol.substr(0, split));
        const std::string_view member = symbol.substr(split + 1);
        const size_t lastArg = owner.rfind('$');
        if (lastArg != std::string::npos && owner.find('.', lastArg) != std::string::npos
            && !member.empty() && member.find_first_of("$<>*[]()") == std::string_view::npos
            && compiler.IsCxxRecord(owner))
            return SpellNestedOwnerKey(compiler, owner) + "." + std::string(member);
    }
    FunctionSymbolSpelling function;
    if (DemangleFunctionSymbol(compiler, symbol, function))
        return SpellFunctionSymbol(compiler, symbol);
    const size_t split = symbol.rfind('.');
    if (split != std::string_view::npos && split > 0 && split + 1 < symbol.size())
    {
        const std::string_view member = symbol.substr(split + 1);
        if (member.find_first_of("$<>.*[]()") == std::string_view::npos)
            return SpellType(compiler, LLVMBackend::TypeAndValue{ .TypeName = std::string(symbol.substr(0, split)) })
                + "." + std::string(member);
    }
    std::string spelled = SpellFunctionSymbol(compiler, symbol);
    if (spelled != symbol) return spelled;
    return SpellType(compiler, LLVMBackend::TypeAndValue{ .TypeName = std::string(symbol) });
}

std::string LLVMBackend::TypeAndValue::ToUniqueString(const LLVMBackend& compiler) const
{
    return MangleType(compiler, *this);
}

bool LLVMBackend::TypeAndValue::SameUniqueString(const TypeAndValue& other,
                                                 const LLVMBackend& compiler) const
{
    // MangleType reads only these inputs of a type that is not a function pointer.
    if (!IsFunctionPointer && !other.IsFunctionPointer && TypeName == other.TypeName
        && IsAlias == other.IsAlias && IsArrayView == other.IsArrayView
        && (IsArrayView ? ElementPointerDepth() == other.ElementPointerDepth()
                        : Pointer == other.Pointer
                            && (!Pointer || ValuePointerDepth() == other.ValuePointerDepth())))
        return true;
    return ToUniqueString(compiler) == other.ToUniqueString(compiler);
}

bool SplitConstTypeArgument(std::string_view arg, std::string& plain, int& constDepth)
{
    constDepth = 0;
    std::string_view rest = arg;
    std::string prefix;
    if (rest.starts_with("alias "))
    {
        prefix = "alias ";
        rest.remove_prefix(6);
    }
    if (rest.starts_with(".a$"))
    {
        prefix = ".a$";
        rest.remove_prefix(3);
    }
    if (rest.starts_with(".c"))
    {
        // Mangled form: ".c<N>$" ahead of the remaining codes.
        const size_t separator = rest.find('$');
        int depth = 0;
        if (separator == std::string_view::npos || !ParseConstDepthToken(rest.substr(0, separator), depth))
            return false;
        plain = prefix + std::string(rest.substr(separator + 1));
        constDepth = depth;
        return true;
    }
    // A view counts like a star; a naked const base lets T* deduce T = const E.
    const bool view = rest.ends_with("[]");
    if (view) rest.remove_suffix(2);
    size_t outer = 0;
    while (outer < rest.size() && rest[rest.size() - 1 - outer] == '*') ++outer;
    std::string_view word = rest.substr(0, rest.size() - outer);
    if (!word.starts_with("(const ") || !word.ends_with(")")) return false;
    word = word.substr(7, word.size() - 8);
    size_t inner = 0;
    while (inner < word.size() && word[word.size() - 1 - inner] == '*') ++inner;
    if (inner == word.size()) return false;
    plain = prefix + std::string(word.substr(0, word.size() - inner)) + std::string(inner + outer, '*')
        + (view ? "[]" : "");
    constDepth = static_cast<int>(inner) + 1;
    return true;
}

std::string JoinConstTypeArgument(const std::string& plain, int constDepth)
{
    if (constDepth <= 0) return plain;
    std::string rest = plain;
    std::string prefix;
    if (rest.starts_with("alias "))
    {
        prefix = "alias ";
        rest.erase(0, 6);
    }
    // A view's `[]` counts as the outermost level: "int[]" at depth 1 is "(const int)[]".
    const bool view = rest.ends_with("[]");
    if (view) rest.erase(rest.size() - 2);
    size_t stars = 0;
    while (stars < rest.size() && rest[rest.size() - 1 - stars] == '*') ++stars;
    if (stars == rest.size() || (stars == 0 && !view)) return plain;
    const size_t levels = stars + (view ? 1 : 0);
    const size_t depth = std::min<size_t>(static_cast<size_t>(constDepth), levels);
    const std::string base = rest.substr(0, rest.size() - stars);
    return prefix + "(const " + base + std::string(depth - 1, '*') + ")"
        + std::string(levels - depth + (view ? 0 : 1), '*') + (view ? "[]" : "");
}
