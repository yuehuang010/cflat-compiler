#pragma once
#include "antlr4-runtime.h"
#include "CFlatRuleContext.h"
#include <type_traits>

// Parse-tree downcasts without RTTI. MSVC's dynamic_cast compares type names while walking
// the class hierarchy; it took ~20% of a Windows compile. Same results as dynamic_cast for
// trees the parser builds: CFlat.g4 has no labeled alternatives, so every generated context
// class is a leaf and a rule index names exactly one class.

// Rule index of a generated context class: its getRuleIndex() on a detached instance.
template <class Ctx>
size_t RuleIndexOfContext()
{
    static const size_t index = Ctx(nullptr, 0).getRuleIndex();
    return index;
}

// dynamic_cast<Ctx*>(node) for a generated CFlatParser context class.
template <class Ctx, class From>
std::conditional_t<std::is_const_v<From>, const Ctx, Ctx>* RuleAs(From* node)
{
    using Result = std::conditional_t<std::is_const_v<From>, const Ctx, Ctx>;
    const antlr4::tree::ParseTree* tree = node;
    if (tree == nullptr || !antlr4::RuleContext::is(*tree)) return nullptr;
    // Every rule node the parser builds is a generated context, so a CFlatRuleContext.
    const auto* rule = static_cast<const CFlatRuleContext*>(static_cast<const antlr4::RuleContext*>(tree));
    if (rule->CachedRuleIndex() != RuleIndexOfContext<std::remove_const_t<Ctx>>()) return nullptr;
    return const_cast<Result*>(static_cast<const Ctx*>(rule));
}

// dynamic_cast<Base*>(node) for an antlr4 tree base class (RuleContext, ParserRuleContext,
// TerminalNode, ErrorNode), using the runtime's tree-type tag.
template <class Base, class From>
std::conditional_t<std::is_const_v<From>, const Base, Base>* TreeAs(From* node)
{
    using Result = std::conditional_t<std::is_const_v<From>, const Base, Base>;
    const antlr4::tree::ParseTree* tree = node;
    if (tree == nullptr || !Base::is(*tree)) return nullptr;
    return const_cast<Result*>(static_cast<const Base*>(tree));
}
