#pragma once
#include "antlr4-runtime.h"
#include <type_traits>
#include <vector>

/*
 * Operator levels the parser leaves out of the tree. Between a conditional and a cast expression
 * the grammar nests twelve rules, and most operands pass through all of them with no operator:
 * half of the tree was such single-child nodes. The parser drops one when it ends
 * (CFlatParserBase::exitRule); asking its parent for it by type puts it back.
 */
namespace operatorlevel
{
    // Set by the LSP server before its first parse: its threads read shared trees, so reads must not edit them.
    inline bool keepAll = false;
    // How tightly the rule binds: 0 = not a level, 1 = cast, 2 = multiplicative, 13 = logical or.
    constexpr int kLoosestKept = 1;
    int Rank(size_t ruleIndex);
    // A compound statement that is the body of a function definition.
    bool IsFunctionBody(const antlr4::ParserRuleContext* level);
    // Owns the levels put back after parsing.
    template <class T> T* Create(antlr4::ParserRuleContext* parent, antlr4::ParserRuleContext* operand);
    template <class T> inline const int kRank = Rank(T(nullptr, 0).getRuleIndex());

    inline int RankOf(const antlr4::tree::ParseTree* node)
    {
        return node != nullptr && antlr4::RuleContext::is(*node)
            ? Rank(static_cast<const antlr4::RuleContext*>(node)->getRuleIndex()) : 0;
    }

    // The operands of a level as they are in the tree: a cast or any level below this one. Code that
    // walks expressions reads these; a typed accessor would put a node back for each skipped level.
    inline std::vector<antlr4::ParserRuleContext*> Operands(const antlr4::tree::ParseTree* level)
    {
        std::vector<antlr4::ParserRuleContext*> operands;
        for (auto* child : level->children)
            if (RankOf(child) > 0) operands.push_back(static_cast<antlr4::ParserRuleContext*>(child));
        return operands;
    }

    // A level from multiplicative up that applies at least one operator.
    inline bool HasOperator(const antlr4::tree::ParseTree* node)
    {
        return node->children.size() > 1 && RankOf(node) > 1;
    }

    // The first operand of a conditional expression (its condition, or all of it), else null.
    inline antlr4::ParserRuleContext* FirstOperand(const antlr4::tree::ParseTree* node)
    {
        return !node->children.empty() && RankOf(node->children.front()) > 0
            ? static_cast<antlr4::ParserRuleContext*>(node->children.front()) : nullptr;
    }
}

// Defined in RuleCast.h, included below.
template <class Ctx, class From>
std::conditional_t<std::is_const_v<From>, const Ctx, Ctx>* RuleAs(From* node);

// Base of every generated CFlatParser context (CFlat.g4 option contextSuperClass). Overrides
// getText: the runtime's version builds a std::stringstream per subtree level, and each stream
// construction takes the CRT global locale lock, contended across LSP pool threads. Same result:
// concatenation of every terminal's text, depth-first.
class CFlatRuleContext : public antlr4::ParserRuleContext
{
public:
    using antlr4::ParserRuleContext::ParserRuleContext;

    // Hide the runtime's versions, which dynamic_cast every rule child. The generated accessors
    // (ctx->postfixExpression(i)) call these unqualified, so they bind here.
    template <typename T>
    T* getRuleContext(size_t i) const
    {
        for (size_t k = 0; k < children.size(); ++k)
            if (auto* typed = ChildAs<T>(k))
                if (i-- == 0) return typed;
        return nullptr;
    }

    template <typename T>
    std::vector<T*> getRuleContexts() const
    {
        std::vector<T*> contexts;
        for (size_t k = 0; k < children.size(); ++k)
            if (auto* typed = ChildAs<T>(k)) contexts.push_back(typed);
        return contexts;
    }

    std::string getText() override
    {
        // Most calls are on a chain of single-child rules over one token.
        antlr4::tree::ParseTree* node = this;
        while (node->children.size() == 1) node = node->children.front();
        if (!antlr4::RuleContext::is(*node)) return node->getText();
        std::string out;
        AppendText(*node, out);
        return out;
    }

private:
    template <typename T>
    T* ChildAs(size_t k) const
    {
        auto* child = children[k];
        if (auto* typed = RuleAs<T>(child)) return typed;
        const int rank = operatorlevel::kRank<T>;
        if (rank <= operatorlevel::kLoosestKept || !antlr4::RuleContext::is(*child)) return nullptr;
        auto* operand = static_cast<antlr4::ParserRuleContext*>(child);
        const int below = operatorlevel::Rank(operand->getRuleIndex());
        if (below == 0 || below >= rank) return nullptr;
        auto* self = const_cast<CFlatRuleContext*>(this);
        return static_cast<T*>(self->children[k] = operatorlevel::Create<T>(self, operand));
    }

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

#include "RuleCast.h"
