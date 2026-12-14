#include "LLVMBackend.h"
#include "PredictionTables.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

namespace
{
constexpr const char* kFileName = "parser_tables.bin";
constexpr const char* kCoreFileName = "parser_tables.core.bin"; // as --init wrote it
// "CPT2". Bump it when a prediction changes without a grammar change (PredictionMemo, ANTLR).
constexpr uint32_t kMagic = 0x32545043;
// Learn writes when at least this many DFA states were simulated: a write costs about 1 ms, 100
// states a few ms in every compile. Once the file has kMaxLearnedEdges (8 bytes each, and every
// compile reads them), it starts over from core.
constexpr size_t kMinLearnedStates = 32;
constexpr size_t kMaxLearnedEdges = 1u << 17;

// Little-endian hosts only, like every host cflat runs on: the arrays are written as they are.
struct Header
{
    uint32_t magic = kMagic;
    uint32_t decisions = 0;
    uint64_t grammarHash = 0;
    uint64_t contentHash = 0;  // of the arrays every compile reads
    uint64_t identityHash = 0; // of the identities behind them, which only Learn reads
    uint32_t llRoots = 0;
    uint32_t nodes = 0;
    uint32_t edges = 0;
    uint32_t identities = 0;
};

uint64_t HashBytes(const void* data, size_t size)
{
    return llvm::xxh3_64bits(llvm::ArrayRef<uint8_t>(static_cast<const uint8_t*>(data), size));
}

// The serialized ATN numbers every decision, state and token type the tables mention.
uint64_t GrammarHash(const CFlatParser& parser)
{
    const auto view = parser.getSerializedATN();
    return HashBytes(view.data(), view.size_bytes());
}
}

// Turns what a parser learned into a PredictionTables. Nodes are numbered in the order of a walk
// over sorted keys, so the same sources always give the same file.
class PredictionTableBuilder
{
public:
    static PredictionTables Build(CFlatParser& parser)
    {
        auto* simulator = parser.getInterpreter<antlr4::atn::ParserATNSimulator>();
        PredictionTableBuilder builder;
        PredictionTables tables;
        for (const auto& dfa : simulator->decisionToDFA)
            tables.sllStart.push_back(builder.AddDfa(dfa.s0, dfa.decision));
        tables.identities = builder.identities;
        builder.AddMemo(MemoizedParserATNSimulator::ThreadMemo(parser.getATN()), tables);

        tables.edgeBegin.reserve(builder.nodes.size() + 1);
        for (const auto& node : builder.nodes)
        {
            tables.edgeBegin.push_back(static_cast<uint32_t>(tables.edges.size()));
            for (const auto& [symbol, target] : node) tables.edges.push_back({ symbol, target });
        }
        tables.edgeBegin.push_back(static_cast<uint32_t>(tables.edges.size()));
        return tables;
    }

    static size_t LearnedStates(CFlatParser& parser)
    {
        size_t count = 0;
        for (const auto& dfa : parser.getInterpreter<antlr4::atn::ParserATNSimulator>()->decisionToDFA)
            count += dfa.states.size();
        return count;
    }

    // Every path of `a` and of `b`. Both hold outcomes of the same simulation, so where both have
    // an edge they agree on it. SLL states are matched by identity, the full-context tries by path.
    static PredictionTables Merge(const PredictionTables& a, const PredictionTables& b)
    {
        using Identities = std::unordered_map<uint64_t, uint32_t>;
        auto byIdentity = [](const PredictionTables& tables)
        {
            Identities nodes;
            for (uint32_t node = 1; node < tables.identities.size(); ++node)
                nodes[tables.identities[node]] = node;
            return nodes;
        };
        auto counterpart = [](const Identities& nodes, uint64_t identity)
        {
            const auto at = nodes.find(identity);
            return at == nodes.end() ? kNone : at->second;
        };
        // nodesA answers only for a `b` node `a` does not reach: built on first need, which a
        // converged cache never has.
        std::optional<Identities> nodesA;
        const Identities nodesB = byIdentity(b);

        PredictionTables merged;
        std::vector<std::pair<uint32_t, uint32_t>> pairs{ { kNone, kNone } }; // by merged node
        llvm::DenseMap<uint64_t, uint32_t> numbers;
        auto number = [&](uint32_t inA, uint32_t inB) -> uint32_t
        {
            if (inA == kNone && inB == kNone) return kNone;
            if (inA == kNone && inB < b.identities.size())
            {
                if (!nodesA) nodesA = byIdentity(a);
                inA = counterpart(*nodesA, b.identities[inB]);
            }
            else if (inB == kNone && inA < a.identities.size()) inB = counterpart(nodesB, a.identities[inA]);
            auto [at, isNew] = numbers.try_emplace((uint64_t{ inA } << 32) | inB,
                                                   static_cast<uint32_t>(pairs.size()));
            if (isNew) pairs.push_back({ inA, inB });
            return at->second;
        };
        auto isOutcome = [](uint32_t target) { return (target & PredictionTables::kAltBit) != 0; };
        // Writes the edges of every numbered node, numbering the nodes they lead to.
        auto expand = [&]
        {
            for (size_t node = merged.edgeBegin.size(); node < pairs.size(); ++node)
            {
                merged.edgeBegin.push_back(static_cast<uint32_t>(merged.edges.size()));
                const auto [inA, inB] = pairs[node]; // a copy: number() grows the vector
                uint32_t i = a.edgeBegin[inA], j = b.edgeBegin[inB];
                const uint32_t endA = a.edgeBegin[inA + 1], endB = b.edgeBegin[inB + 1];
                while (i < endA || j < endB)
                {
                    const bool takeA = i < endA && (j == endB || a.edges[i].symbol <= b.edges[j].symbol);
                    const bool takeB = j < endB && (i == endA || b.edges[j].symbol <= a.edges[i].symbol);
                    const uint32_t symbol = takeA ? a.edges[i].symbol : b.edges[j].symbol;
                    const uint32_t targetA = takeA ? a.edges[i++].target : kNone;
                    const uint32_t targetB = takeB ? b.edges[j++].target : kNone;
                    merged.edges.push_back({ symbol, isOutcome(targetA) ? targetA
                        : isOutcome(targetB) ? targetB : number(targetA, targetB) });
                }
            }
        };

        for (size_t decision = 0; decision < a.sllStart.size(); ++decision)
            merged.sllStart.push_back(number(a.sllStart[decision], b.sllStart[decision]));
        expand();
        for (const auto& [inA, inB] : pairs)
            merged.identities.push_back(inA != kNone ? a.identities[inA] : b.identities[inB]);

        for (size_t decision = 0; decision < a.sllStart.size(); ++decision)
        {
            merged.llBegin.push_back(static_cast<uint32_t>(merged.llRoots.size()));
            const auto rootsA = a.FullContextRoots(decision);
            const auto rootsB = b.FullContextRoots(decision);
            for (size_t i = 0, j = 0; i < rootsA.size() || j < rootsB.size();)
            {
                const uint32_t framesA = i < rootsA.size() ? rootsA[i].frames : UINT32_MAX;
                const uint32_t framesB = j < rootsB.size() ? rootsB[j].frames : UINT32_MAX;
                const uint32_t inA = framesA <= framesB ? rootsA[i++].node : kNone;
                const uint32_t inB = framesB <= framesA ? rootsB[j++].node : kNone;
                merged.llRoots.push_back({ std::min(framesA, framesB), number(inA, inB) });
            }
        }
        merged.llBegin.push_back(static_cast<uint32_t>(merged.llRoots.size()));
        expand();
        merged.edgeBegin.push_back(static_cast<uint32_t>(merged.edges.size()));
        return merged;
    }

private:
    using DFAState = antlr4::dfa::DFAState;
    static constexpr uint32_t kNone = PredictionTables::kMiss; // the node without edges

    uint32_t NewNode()
    {
        nodes.emplace_back();
        return static_cast<uint32_t>(nodes.size() - 1);
    }

    // A DFA state is its ordered configuration set, so equal identities are the same state in any
    // process. At 64 bits, two of 100,000 states collide with a chance of 3 in 10 billion.
    uint32_t NewSllNode(const DFAState& state, size_t decision)
    {
        std::vector<uint64_t> parts{ decision };
        for (const auto& config : state.configs->configs)
        {
            parts.push_back(config->state->stateNumber);
            parts.push_back(config->alt);
            parts.push_back(config->reachesIntoOuterContext);
            parts.push_back(config->context == nullptr ? 0 : config->context->hashCode());
        }
        identities.push_back(HashBytes(parts.data(), parts.size() * sizeof(parts[0])));
        return NewNode();
    }

    uint32_t AddDfa(const DFAState* start, size_t decision)
    {
        if (start == nullptr) return PredictionTables::kMiss;
        std::unordered_map<const DFAState*, uint32_t> numbers{ { start, NewSllNode(*start, decision) } };
        std::vector<const DFAState*> pending{ start };
        for (size_t i = 0; i < pending.size(); ++i)
        {
            const DFAState* state = pending[i];
            const uint32_t number = numbers.at(state);
            std::map<uint32_t, const DFAState*> sorted;
            for (const auto& [symbol, target] : state->edges) sorted[static_cast<uint32_t>(symbol)] = target;
            for (const auto& [symbol, target] : sorted)
            {
                // The order of tests is execATN's. A syntax error stays a miss.
                if (target == nullptr || target == antlr4::atn::ATNSimulator::ERROR.get()) continue;
                if (target->requiresFullContext)
                    nodes[number][symbol] = PredictionTables::kFullContext;
                else if (target->isAcceptState)
                {
                    if (target->predicates.empty() && target->prediction != 0)
                        nodes[number][symbol] = PredictionTables::kAltBit | static_cast<uint32_t>(target->prediction);
                }
                else
                {
                    auto [at, isNew] = numbers.try_emplace(target, 0);
                    if (isNew)
                    {
                        at->second = NewSllNode(*target, decision);
                        pending.push_back(target);
                    }
                    nodes[number][symbol] = at->second;
                }
            }
        }
        return numbers.at(start);
    }

    void AddMemo(const MemoizedParserATNSimulator::Memo& memo, PredictionTables& tables)
    {
        std::unordered_map<uint32_t, std::map<uint32_t, uint32_t>> tries; // memo node -> edges
        for (const auto& [key, target] : memo.edges)
            tries[static_cast<uint32_t>(key >> 32)][static_cast<uint32_t>(key)] = target;
        // Ordered by {decision, frame count, frames}.
        std::map<std::pair<uint32_t, uint32_t>, std::map<std::u32string, uint32_t>> roots;
        for (const auto& [key, root] : memo.roots)
            roots[{ static_cast<uint32_t>(key[0]), static_cast<uint32_t>(key.size() - 1) }][key.substr(1)] = root;

        auto next = roots.begin();
        for (uint32_t decision = 0; decision < tables.sllStart.size(); ++decision)
        {
            tables.llBegin.push_back(static_cast<uint32_t>(tables.llRoots.size()));
            for (; next != roots.end() && next->first.first == decision; ++next)
            {
                const uint32_t top = NewNode();
                tables.llRoots.push_back({ next->first.second, top });
                for (const auto& [frames, root] : next->second)
                {
                    uint32_t node = top;
                    for (const char32_t frame : frames)
                    {
                        auto edge = nodes[node].find(static_cast<uint32_t>(frame));
                        if (edge == nodes[node].end())
                        {
                            const uint32_t child = NewNode();
                            edge = nodes[node].emplace(static_cast<uint32_t>(frame), child).first;
                        }
                        node = edge->second;
                    }
                    CopyTrie(tries, root, node);
                }
            }
        }
        tables.llBegin.push_back(static_cast<uint32_t>(tables.llRoots.size()));
    }

    void CopyTrie(const std::unordered_map<uint32_t, std::map<uint32_t, uint32_t>>& tries,
                  uint32_t from, uint32_t to)
    {
        const auto trie = tries.find(from);
        if (trie == tries.end()) return;
        for (const auto& [symbol, target] : trie->second)
        {
            if (target & PredictionTables::kAltBit)
            {
                nodes[to][symbol] = target;
                continue;
            }
            const uint32_t child = NewNode();
            nodes[to][symbol] = child;
            CopyTrie(tries, target, child);
        }
    }

    // Node 0 stays empty: PredictionTables::kMiss.
    std::deque<std::map<uint32_t, uint32_t>> nodes = std::deque<std::map<uint32_t, uint32_t>>(1);
    std::vector<uint64_t> identities{ 0 }; // of node 0 and the SLL nodes, which come first
};

const PredictionTables* PredictionTables::Shared(const CFlatParser& parser)
{
    static const std::unique_ptr<const PredictionTables> shared = [&]() -> std::unique_ptr<const PredictionTables>
    {
        const std::string cacheDir = LLVMBackend::GetCflatCacheDir();
        if (cacheDir.empty()) return nullptr;
        auto tables = std::make_unique<PredictionTables>();
        if (!tables->Read(std::filesystem::path(cacheDir) / kFileName, GrammarHash(parser),
                          parser.getATN().getNumberOfDecisions(), false))
            return nullptr;
        return tables;
    }();
    return shared.get();
}

bool PredictionTables::Read(const std::filesystem::path& path, uint64_t grammarHash,
                            size_t decisionCount, bool withIdentities)
{
    // Read, not mapped: a later --init must be able to replace the file on Windows.
    std::ifstream in(path, std::ios::binary);
    Header header;
    if (!in || !in.read(reinterpret_cast<char*>(&header), sizeof(header))) return false;
    if (header.magic != kMagic || header.grammarHash != grammarHash || header.decisions != decisionCount)
        return false;
    std::error_code ec;
    const uint64_t words = uint64_t{header.decisions} * 2 + 1 + uint64_t{header.llRoots} * 2
                         + uint64_t{header.nodes} + 1 + uint64_t{header.edges} * 2
                         + uint64_t{header.identities} * 2;
    if (std::filesystem::file_size(path, ec) != sizeof(header) + words * sizeof(uint32_t) || ec) return false;

    sllStart.resize(header.decisions);
    llBegin.resize(size_t{header.decisions} + 1);
    llRoots.resize(header.llRoots);
    edgeBegin.resize(size_t{header.nodes} + 1);
    edges.resize(header.edges);
    uint64_t hash = 0;
    auto read = [&](auto& array) {
        const size_t size = array.size() * sizeof(array[0]);
        in.read(reinterpret_cast<char*>(array.data()), static_cast<std::streamsize>(size));
        hash = hash * 31 + HashBytes(array.data(), size);
    };
    read(sllStart); read(llBegin); read(llRoots); read(edgeBegin); read(edges);
    if (!in || hash != header.contentHash) return false;
    if (!withIdentities) return true;
    identities.resize(header.identities);
    hash = 0;
    read(identities);
    return in && hash == header.identityHash;
}

bool PredictionTables::Write(const std::filesystem::path& path, uint64_t grammarHash) const
{
    Header header;
    header.decisions = static_cast<uint32_t>(sllStart.size());
    header.grammarHash = grammarHash;
    header.llRoots = static_cast<uint32_t>(llRoots.size());
    header.nodes = static_cast<uint32_t>(edgeBegin.size() - 1);
    header.edges = static_cast<uint32_t>(edges.size());
    auto hashArray = [&](const auto& array) {
        header.contentHash = header.contentHash * 31 + HashBytes(array.data(), array.size() * sizeof(array[0]));
    };
    hashArray(sllStart); hashArray(llBegin); hashArray(llRoots); hashArray(edgeBegin); hashArray(edges);
    header.identities = static_cast<uint32_t>(identities.size());
    header.identityHash = HashBytes(identities.data(), identities.size() * sizeof(identities[0]));

    // Written beside the target and renamed, so a compile never reads half a file.
    std::filesystem::path temp = path;
    temp += ".tmp" + std::to_string(llvm::sys::Process::getProcessId());
    std::error_code ec;
    bool written = false;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        auto write = [&](const auto& array) {
            out.write(reinterpret_cast<const char*>(array.data()),
                      static_cast<std::streamsize>(array.size() * sizeof(array[0])));
        };
        write(sllStart); write(llBegin); write(llRoots); write(edgeBegin); write(edges); write(identities);
        written = static_cast<bool>(out.flush());
    }
    if (written) std::filesystem::rename(temp, path, ec);
    if (written && !ec) return true;
    std::error_code ignored;
    std::filesystem::remove(temp, ignored);
    return false;
}

bool PredictionTables::Train(const std::filesystem::path& sourceDir)
{
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(sourceDir, ec))
        if (entry.path().extension() == ".cb") files.push_back(entry.path());
    std::sort(files.begin(), files.end());

    bool released = false;
    std::unique_ptr<PredictionTables> tables;
    uint64_t grammarHash = 0;
    for (const auto& file : files)
    {
        std::ifstream stream(file);
        if (!stream) continue;
        SourceInputStream input(stream);
        SourceLexer lexer(&input);
        antlr4::CommonTokenStream tokens(&lexer);
        CFlatParser parser(&tokens);
        MemoizedParserATNSimulator::Install(parser, nullptr);
        // Start from nothing, so the file depends on `sourceDir` alone.
        if (!std::exchange(released, true)) MemoizedParserATNSimulator::ReleaseTables(parser);
        lexer.removeErrorListeners();
        parser.removeErrorListeners();
        parser.compilationUnit();
        if (&file == &files.back())
        {
            tables = std::make_unique<PredictionTables>(PredictionTableBuilder::Build(parser));
            grammarHash = GrammarHash(parser);
        }
    }
    const std::filesystem::path cacheDir = LLVMBackend::GetCflatCacheDir();
    return tables != nullptr && tables->Write(cacheDir / kCoreFileName, grammarHash)
        && tables->Write(cacheDir / kFileName, grammarHash);
}

void PredictionTables::Learn()
{
    // The DFA belongs to the process and the memo to the thread, so any parser reaches them.
    SourceInputStream input("");
    SourceLexer lexer(&input);
    antlr4::CommonTokenStream tokens(&lexer);
    CFlatParser parser(&tokens);
    if (Shared(parser) == nullptr || PredictionTableBuilder::LearnedStates(parser) < kMinLearnedStates) return;
    llvm::TimeTraceScope scope("LearnParserTables");
    const std::filesystem::path cacheDir = LLVMBackend::GetCflatCacheDir();
    const uint64_t grammarHash = GrammarHash(parser);
    // Read again: another compile may have added to the file since this one started.
    const size_t decisionCount = parser.getATN().getNumberOfDecisions();
    PredictionTables current;
    if (!current.Read(cacheDir / kFileName, grammarHash, decisionCount, true)) return;
    const bool restart = current.edges.size() > kMaxLearnedEdges;
    if (restart && !current.Read(cacheDir / kCoreFileName, grammarHash, decisionCount, true)) return;
    // A superset of `current`, so the same number of edges means nothing is new.
    const PredictionTables merged = PredictionTableBuilder::Merge(current, PredictionTableBuilder::Build(parser));
    if (restart || merged.edges.size() != current.edges.size()) merged.Write(cacheDir / kFileName, grammarHash);
}
