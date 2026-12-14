#pragma once
#include "antlr4-runtime.h"
#include "platform/AntlrCompat.h"
#include "PredictionTables.h"
#include "llvm/ADT/DenseMap.h"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

/*
 * Memoizes full-context (LL) predictions. ANTLR caches SLL predictions in its DFA, but when SLL is
 * ambiguous it re-simulates the ATN with the whole rule stack, every time; that simulation was most
 * of the parse time.
 *
 * The outcome is a function of the decision, the tokens the simulation read, and the part of the
 * rule stack it popped. While a simulation runs, the overrides record both: computeReachSet sees
 * each token, and closureCheckingStopState sees each pop. Popping the node of caller frame k (0 =
 * innermost) puts frames 0 .. k in the key, and so does popping a merged node whose shortest path
 * to the root is as long; frames further out are carried along unread and cannot change the result.
 * Not memoized: a simulation that reached the bottom of the stack or found no viable alternative.
 *
 * Exact only for a grammar without predicates, actions or precedence rules (CFlat.g4 has none;
 * Memoizable checks the ATN once). The memo is per thread and lives as long as the thread, so
 * later files reuse it; kMaxEdges bounds it in a long-running language server.
 *
 * PredictionTables, when `--init` wrote them, are asked before either phase.
 */
class MemoizedParserATNSimulator final : public antlr4::atn::ParserATNSimulator
{
    using Base = antlr4::atn::ParserATNSimulator;
    using PredictionContext = antlr4::atn::PredictionContext;

public:
    // Replaces `parser`'s simulator. Error listeners no longer see a report for a memoized
    // ambiguity; the compiler's listeners ignore those reports.
    static void Install(CFlatParser& parser) { Install(parser, PredictionTables::Shared(parser)); }

    static void Install(CFlatParser& parser, const PredictionTables* tables)
    {
        auto* old = parser.getInterpreter<Base>();
        if (!Memoizable(old->atn)) return;
        auto* replacement = new MemoizedParserATNSimulator(&parser, *old, tables);
        parser.setInterpreter(replacement); // owned by the parser, which frees the old one
    }

    MemoizedParserATNSimulator(antlr4::Parser* parser, Base& old, const PredictionTables* tables)
        : Base(parser, old.atn, old.decisionToDFA, old.getSharedContextCache()), tables(tables) {}

    size_t adaptivePredict(antlr4::TokenStream* input, size_t decision,
                           antlr4::ParserRuleContext* outerContext) override
    {
        if (tables != nullptr && getPredictionMode() == antlr4::atn::PredictionMode::LL)
            if (const size_t alt = PredictFromTables(*input, decision, outerContext); alt != 0)
                return alt;
        return Base::adaptivePredict(input, decision, outerContext);
    }

    // Drops the DFA (shared by the process) and this thread's memo. A later parse rebuilds what it
    // needs; no other parser may be running.
    static void ReleaseTables(CFlatParser& parser)
    {
        parser.getInterpreter<antlr4::atn::ParserATNSimulator>()->clearDFA();
        ThreadMemo(parser.getATN()) = Memo();
    }

protected:
    std::unique_ptr<antlr4::atn::ATNConfigSet> computeStartState(
        antlr4::atn::ATNState* p, antlr4::RuleContext* ctx, bool fullCtx) override
    {
        if (!fullCtx || getPredictionMode() != antlr4::atn::PredictionMode::LL)
            return Base::computeStartState(p, ctx, fullCtx);
        hitAlt = Lookup(*_input, _startIndex, _dfa->decision, ctx);
        if (hitAlt != 0) return std::make_unique<antlr4::atn::ATNConfigSet>(true);
        recording = true;
        framesRead = 0;
        tokensRead.clear();
        callerLevels.clear(); // the first closure call brings the context to capture
        return Base::computeStartState(p, ctx, fullCtx);
    }

    size_t execATNWithFullContext(antlr4::dfa::DFA& dfa, antlr4::dfa::DFAState* D,
                                  antlr4::atn::ATNConfigSet* s0, antlr4::TokenStream* input,
                                  size_t startIndex, antlr4::ParserRuleContext* outerContext) override
    {
        if (hitAlt != 0) return std::exchange(hitAlt, 0);
        const size_t alt = Base::execATNWithFullContext(dfa, D, s0, input, startIndex, outerContext);
        if (recording) Store(alt);
        recording = false;
        return alt;
    }

    std::unique_ptr<antlr4::atn::ATNConfigSet> computeReachSet(
        antlr4::atn::ATNConfigSet* closure, size_t t, bool fullCtx) override
    {
        if (recording && fullCtx) tokensRead.push_back(static_cast<uint32_t>(t));
        return Base::computeReachSet(closure, t, fullCtx);
    }

    void closureCheckingStopState(Ref<antlr4::atn::ATNConfig> const& config,
                                  antlr4::atn::ATNConfigSet* configs,
                                  antlr4::atn::ATNConfig::Set& closureBusy, bool collectPredicates,
                                  bool fullCtx, int depth, bool treatEofAsEpsilon) override
    {
        if (recording && callerLevels.empty()) CaptureCallers(config->context);
        if (recording && fullCtx && config->state != nullptr
            && config->state->getStateType() == antlr4::atn::ATNStateType::RULE_STOP)
        {
            // An empty context is the bottom of the stack: that the stack ends there decides too.
            const size_t exposed = config->context->isEmpty() ? kUnknown : FramesExposedBy(*config->context);
            framesRead = std::max(framesRead, exposed);
            if (framesRead > kMaxFrames) recording = false;
        }
        Base::closureCheckingStopState(config, configs, closureBusy, collectPredicates, fullCtx,
                                       depth, treatEofAsEpsilon);
    }

    antlr4::NoViableAltException noViableAlt(antlr4::TokenStream* input,
                                             antlr4::ParserRuleContext* outerContext,
                                             antlr4::atn::ATNConfigSet* configs, size_t startIndex,
                                             bool deleteConfigs) override
    {
        recording = false;
        return Base::noViableAlt(input, outerContext, configs, startIndex, deleteConfigs);
    }

private:
    friend class PredictionTableBuilder;

    static constexpr size_t kMaxFrames = 48;
    static constexpr size_t kMaxEdges = 1u << 20;
    static constexpr size_t kMaxPopSearch = 256;
    static constexpr size_t kUnknown = SIZE_MAX;
    static constexpr uint32_t kAltBit = 1u << 31;

    struct KeyHash
    {
        using is_transparent = void;
        size_t operator()(std::u32string_view key) const { return std::hash<std::u32string_view>{}(key); }
    };

    struct Memo
    {
        // Per decision, the ascending frame counts that some stored outcome depends on.
        std::vector<std::vector<uint32_t>> frameCounts;
        // {decision, invoking states of the innermost frames} -> root of its token trie.
        std::unordered_map<std::u32string, uint32_t, KeyHash, std::equal_to<>> roots;
        // (trie node << 32 | token) -> next node, or kAltBit | predicted alternative.
        llvm::DenseMap<uint64_t, uint32_t> edges;
        uint32_t nextNode = 0;
    };

    static Memo& ThreadMemo(const antlr4::atn::ATN& atn)
    {
        // Every simulator here parses CFlat.g4, whose ATN is one static object.
        thread_local Memo memo;
        if (memo.frameCounts.empty()) memo.frameCounts.resize(atn.decisionToState.size());
        return memo;
    }

    static bool Memoizable(const antlr4::atn::ATN& atn)
    {
        static const bool result = [&] {
            for (const auto* state : atn.states)
                for (const auto& transition : state->transitions)
                {
                    const auto type = transition->getTransitionType();
                    if (type == antlr4::atn::TransitionType::PREDICATE
                        || type == antlr4::atn::TransitionType::PRECEDENCE
                        || type == antlr4::atn::TransitionType::ACTION) return false;
                }
            return true;
        }();
        return result;
    }

    // Remembers the context nodes of the innermost kMaxFrames callers: `initial` is the rule stack
    // the simulation starts from, one node per frame, with the empty root below the last frame.
    void CaptureCallers(const Ref<const PredictionContext>& initial)
    {
        callerLevels.clear();
        const PredictionContext* node = initial.get();
        callerStack = initial; // keeps every captured node alive, so no address is reused
        for (size_t level = 0; level <= kMaxFrames; ++level)
        {
            callerLevels[node] = level;
            if (node->isEmpty()) break;
            node = node->getParent(0).get();
        }
    }

    // Caller frames exposed by popping `context`; kUnknown when the search gives up or the path
    // reaches the root past the captured callers.
    size_t FramesExposedBy(const PredictionContext& context)
    {
        size_t exposed = 0;
        pending.assign(1, { &context, 0 });
        for (size_t visited = 0; !pending.empty(); ++visited)
        {
            if (visited == kMaxPopSearch) return kUnknown;
            const auto [node, steps] = pending.back();
            pending.pop_back();
            if (auto caller = callerLevels.find(node); caller != callerLevels.end())
            {
                if (caller->second + 1 > steps) exposed = std::max(exposed, caller->second + 1 - steps);
                continue;
            }
            for (size_t i = 0; i < node->size(); ++i)
            {
                if (node->getReturnState(i) == PredictionContext::EMPTY_RETURN_STATE) return kUnknown;
                pending.push_back({ node->getParent(i).get(), steps + 1 });
            }
        }
        return exposed;
    }

    // The alternative the tables hold for the current input, or 0. Leaves the input where it was.
    size_t PredictFromTables(antlr4::TokenStream& input, size_t decision, antlr4::RuleContext* ctx)
    {
        const size_t start = input.index();
        uint32_t outcome = WalkTokens(input, tables->SllStart(decision));
        if (outcome == PredictionTables::kFullContext)
        {
            CollectFrames(ctx);
            outcome = PredictionTables::kMiss;
            for (const auto& root : tables->FullContextRoots(decision))
            {
                if (root.frames > frames.size()) break;
                uint32_t node = root.node;
                for (uint32_t i = 0; i < root.frames && node != PredictionTables::kMiss; ++i)
                    node = tables->Next(node, static_cast<uint32_t>(frames[i]));
                if (node == PredictionTables::kMiss) continue;
                input.seek(start);
                outcome = WalkTokens(input, node);
                if (outcome != PredictionTables::kMiss) break;
            }
            // What this thread learned itself, without rebuilding the SLL states that lead there.
            if (outcome == PredictionTables::kMiss)
                if (const size_t alt = Lookup(input, start, decision, ctx); alt != 0)
                    outcome = PredictionTables::kAltBit | static_cast<uint32_t>(alt);
        }
        input.seek(start);
        return outcome & ~PredictionTables::kAltBit;
    }

    uint32_t WalkTokens(antlr4::TokenStream& input, uint32_t node) const
    {
        while (node != PredictionTables::kMiss)
        {
            const size_t t = input.LA(1);
            node = tables->Next(node, static_cast<uint32_t>(t));
            if (node & PredictionTables::kAltBit) break;
            if (t != cflat::kTokenEOF) input.consume();
        }
        return node;
    }

    // The invoking states of the rule stack, innermost first.
    void CollectFrames(antlr4::RuleContext* ctx)
    {
        frames.clear();
        for (auto* frame = ctx; frame != nullptr && frame->parent != nullptr
                                && frame != &antlr4::ParserRuleContext::EMPTY
                                && frames.size() < kMaxFrames;
             frame = static_cast<antlr4::RuleContext*>(frame->parent))
            frames.push_back(static_cast<char32_t>(frame->invokingState));
    }

    // The alternative stored for the input at `start`, or 0. Leaves the rule stack in `frames`.
    size_t Lookup(antlr4::TokenStream& input, size_t start, size_t decision, antlr4::RuleContext* ctx)
    {
        CollectFrames(ctx);
        // Looked up per call, not held: a cached parse tree keeps its parser past the thread.
        Memo& memo = ThreadMemo(atn);
        key.assign(1, static_cast<char32_t>(decision));
        for (const uint32_t count : memo.frameCounts[decision])
        {
            if (count > frames.size()) break;
            key.append(frames, key.size() - 1, count + 1 - key.size());
            const auto root = memo.roots.find(std::u32string_view(key));
            if (root == memo.roots.end()) continue;
            uint32_t node = root->second;
            input.seek(start);
            while (true)
            {
                const size_t t = input.LA(1);
                const auto edge = memo.edges.find(EdgeKey(node, static_cast<uint32_t>(t)));
                if (edge == memo.edges.end()) break;
                if (edge->second & kAltBit) return edge->second & ~kAltBit;
                node = edge->second;
                if (t != cflat::kTokenEOF) input.consume();
            }
        }
        return 0;
    }

    void Store(size_t alt)
    {
        if (framesRead > frames.size() || tokensRead.empty() || alt == 0) return;
        Memo& memo = ThreadMemo(atn);
        if (memo.edges.size() > kMaxEdges)
        {
            memo.edges.clear();
            memo.roots.clear();
            for (auto& counts : memo.frameCounts) counts.clear();
        }
        const size_t decision = _dfa->decision;
        auto& counts = memo.frameCounts[decision];
        const auto at = std::lower_bound(counts.begin(), counts.end(), framesRead);
        if (at == counts.end() || *at != framesRead) counts.insert(at, static_cast<uint32_t>(framesRead));
        key.assign(1, static_cast<char32_t>(decision));
        key.append(frames, 0, framesRead);
        auto [root, isNew] = memo.roots.try_emplace(key, memo.nextNode);
        if (isNew) ++memo.nextNode;
        uint32_t node = root->second;
        for (size_t i = 0; i + 1 < tokensRead.size(); ++i)
        {
            auto [edge, added] = memo.edges.try_emplace(EdgeKey(node, tokensRead[i]), memo.nextNode);
            if (added) ++memo.nextNode;
            node = edge->second;
        }
        memo.edges[EdgeKey(node, tokensRead.back())] = kAltBit | static_cast<uint32_t>(alt);
    }

    static uint64_t EdgeKey(uint32_t node, uint32_t token) { return (uint64_t{node} << 32) | token; }

    const PredictionTables* tables; // null when `--init` wrote none for this grammar

    // State of the prediction in progress.
    size_t hitAlt = 0;
    bool recording = false;
    size_t framesRead = 0;
    std::u32string frames;  // invoking states of the rule stack, innermost first
    std::u32string key;
    std::vector<uint32_t> tokensRead;
    Ref<const PredictionContext> callerStack;
    llvm::DenseMap<const PredictionContext*, size_t> callerLevels; // 0 = innermost caller
    std::vector<std::pair<const PredictionContext*, size_t>> pending; // scratch of FramesExposedBy
};
