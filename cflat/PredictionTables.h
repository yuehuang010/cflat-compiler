#pragma once
#include "antlr4-runtime.h"
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

class CFlatParser;

/*
 * The parser's prediction tables, learned once by `cflat --init` and read by every later run.
 * ANTLR rebuilds them in each process by simulating the grammar, which was about half of the
 * compile time of an ordinary program.
 *
 * One read-only automaton answers both prediction phases. A node has edges sorted by symbol; an
 * edge leads to another node or to an outcome. The SLL phase reads token types only. The full-context
 * phase reads the invoking states of the innermost `count` caller frames, then token types (see
 * MemoizedParserATNSimulator). Every stored path ends in the outcome the simulation had, so a
 * path that is not stored is the only miss, and ANTLR then answers as if there were no tables.
 *
 * The outcome depends on the grammar alone: the file records the grammar's hash and a file written
 * for another grammar is ignored.
 *
 * A compile whose source the tables did not cover adds what it learned (Learn), so the next compile
 * of that source does not simulate it again.
 */
class PredictionTables
{
public:
    static constexpr uint32_t kAltBit = 1u << 31;        // outcome: kAltBit | alternative
    static constexpr uint32_t kFullContext = UINT32_MAX; // outcome: ask the full-context phase
    static constexpr uint32_t kMiss = 0;                 // node 0 has no edges and is no target

    // The tables of the resolved cache directory, read once per process; null when there are none.
    static const PredictionTables* Shared(const CFlatParser& parser);

    // Parses every .cb file of `sourceDir` and writes what the parser learned. False on an I/O error.
    static bool Train(const std::filesystem::path& sourceDir);

    // Adds what the parses of this thread learned to the file of the resolved cache directory, when
    // there is such a file and enough to add. Any failure leaves the old file. No parser may be
    // running on another thread.
    static void Learn();

    uint32_t SllStart(size_t decision) const { return sllStart[decision]; }

    struct Root
    {
        uint32_t frames; // how many caller frames the paths below `node` start with
        uint32_t node;
    };

    // The full-context roots of a decision, fewest frames first.
    std::span<const Root> FullContextRoots(size_t decision) const
    {
        return std::span(llRoots).subspan(llBegin[decision], llBegin[decision + 1] - llBegin[decision]);
    }

    uint32_t Next(uint32_t node, uint32_t symbol) const
    {
        // Branchless: a node's symbols are sorted and unique, so the match (if any) stays inside
        // [first, first + length) while the window halves, and one compare at the end settles it.
        uint32_t length = edgeBegin[node + 1] - edgeBegin[node];
        if (length == 0) return kMiss;
        const Edge* first = edges.data() + edgeBegin[node];
        while (length > 1)
        {
            const uint32_t half = length / 2;
            first = first[half].symbol <= symbol ? first + half : first;
            length -= half;
        }
        return first->symbol == symbol ? first->target : kMiss;
    }

private:
    friend class PredictionTableBuilder;

    struct Edge
    {
        uint32_t symbol;
        uint32_t target;
    };

    bool Read(const std::filesystem::path& path, uint64_t grammarHash, size_t decisionCount,
              bool withIdentities);
    bool Write(const std::filesystem::path& path, uint64_t grammarHash) const;

    std::vector<uint32_t> sllStart;  // per decision; kMiss when not learned
    std::vector<uint32_t> llBegin;   // per decision, into llRoots; one extra
    std::vector<Root> llRoots;
    std::vector<uint32_t> edgeBegin; // per node, into edges; one extra
    std::vector<Edge> edges;         // sorted by symbol within a node
    std::vector<uint64_t> identities; // of node 0 and the SLL nodes, which come first; for merging
};
