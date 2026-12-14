#pragma once
#include "antlr4-runtime.h"
#include "CFlatRuleContext.h"
#include <cstring>
#include <type_traits>

// Parse-tree downcasts without RTTI. MSVC's dynamic_cast compares type names while walking
// the class hierarchy; it took ~20% of a Windows compile. Same results as dynamic_cast for
// trees the parser builds: CFlat.g4 has no labeled alternatives, so every generated context
// class is a leaf and its vtable pointer names exactly one class. Identical-code folding cannot
// merge two of them: each class has its own getRuleIndex().

// First word of a polymorphic object: its vtable pointer (Itanium and MSVC ABIs).
inline const void* VTableOf(const antlr4::tree::ParseTree& node)
{
    const void* vtable;
    std::memcpy(&vtable, static_cast<const void*>(&node), sizeof vtable);
    return vtable;
}

template <class Ctx>
inline const void* const kContextVTable = VTableOf(Ctx(nullptr, 0));

// dynamic_cast<Ctx*>(node) for a generated CFlatParser context class.
template <class Ctx, class From>
std::conditional_t<std::is_const_v<From>, const Ctx, Ctx>* RuleAs(From* node)
{
    using Plain = std::remove_const_t<Ctx>;
    static_assert(std::is_base_of_v<CFlatRuleContext, Plain> && !std::is_same_v<CFlatRuleContext, Plain>);
    const antlr4::tree::ParseTree* tree = node;
    if (tree == nullptr || VTableOf(*tree) != kContextVTable<Plain>) return nullptr;
    using Result = std::conditional_t<std::is_const_v<From>, const Ctx, Ctx>;
    return const_cast<Result*>(static_cast<const Ctx*>(static_cast<const CFlatRuleContext*>(
        static_cast<const antlr4::RuleContext*>(tree))));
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

// A rule node whose whole span is one token (an identifier or literal operand chain). No
// construct a pre-scan acts on fits in one token; an empty rule (start after stop) is not one.
inline bool SpansOneToken(const antlr4::tree::ParseTree* node)
{
    const auto* rule = TreeAs<antlr4::ParserRuleContext>(node);
    return rule != nullptr && rule->getStart() != nullptr && rule->getStart() == rule->getStop();
}
