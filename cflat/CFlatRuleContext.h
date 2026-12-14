#pragma once
#include "antlr4-runtime.h"
#include <atomic>
#include <vector>

// Base of every generated CFlatParser context (CFlat.g4 option contextSuperClass). Overrides
// getText: the runtime's version builds a std::stringstream per subtree level, and each stream
// construction takes the CRT global locale lock, contended across LSP pool threads. Same result:
// concatenation of every terminal's text, depth-first.
class CFlatRuleContext : public antlr4::ParserRuleContext
{
public:
    using antlr4::ParserRuleContext::ParserRuleContext;

    // getRuleIndex() without the virtual call: RuleAs runs it on nearly every node a subtree
    // walk visits. Filled on first use; relaxed atomic because core trees are shared across
    // LSP threads (every writer stores the same value).
    size_t CachedRuleIndex() const
    {
        size_t index = ruleIndex_.load(std::memory_order_relaxed);
        if (index == kNoRuleIndex)
        {
            index = getRuleIndex();
            ruleIndex_.store(index, std::memory_order_relaxed);
        }
        return index;
    }

    std::string getText() override
    {
        std::string out;
        AppendText(*this, out);
        return out;
    }

private:
    static constexpr size_t kNoRuleIndex = SIZE_MAX;
    mutable std::atomic<size_t> ruleIndex_{ kNoRuleIndex };

    static void AppendText(antlr4::tree::ParseTree& tree, std::string& out)
    {
        std::vector<antlr4::tree::ParseTree*> pending;
        for (auto it = tree.children.rbegin(); it != tree.children.rend(); ++it)
            pending.push_back(*it);
        while (!pending.empty())
        {
            auto* node = pending.back();
            pending.pop_back();
            if (antlr4::RuleContext::is(*node))
            {
                const auto& children = node->children;
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                    pending.push_back(*it);
            }
            else
                out += node->getText();
        }
    }
};

// After the class: RuleAs reads CFlatRuleContext::CachedRuleIndex.
#include "RuleCast.h"
