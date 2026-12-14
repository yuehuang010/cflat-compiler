#pragma once
#include "platform/AntlrCompat.h"
#include "CFlatRuleContext.h"
#include "platform/PageBlock.h"
#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

/*
 * Parse tree nodes placed in blocks. The runtime's tracker makes one heap allocation per node and
 * lists them all in one vector, which doubles as it grows; a large source has over a million nodes.
 * A block fills with nodes from the front and with their positions from the back.
 *
 * The nodes of a function body go to page blocks of their own, so a body can leave memory once its
 * code exists (ReleaseBody): most of a large source's tree is bodies, and each is compiled once.
 */
class ParseTreeArena
{
public:
    ParseTreeArena() = default;
    ParseTreeArena(const ParseTreeArena&) = delete;
    ParseTreeArena& operator=(const ParseTreeArena&) = delete;
    ~ParseTreeArena()
    {
        for (const HeapBlock& block : blocks_) block.Destroy(0, block.nodes);
        for (const BodyBlock& block : bodyBlocks_)
            if (block.bytes != nullptr) block.Destroy(0, block.nodes);
    }

    template <typename T, typename... Args>
    T* createInstance(Args&&... args)
    {
        static_assert(std::is_base_of_v<antlr4::tree::ParseTree, T>);
        static_assert(alignof(T) <= kUnit && sizeof(T) <= kFirstBlock / 4);
        constexpr size_t bytes = (sizeof(T) + kUnit - 1) / kUnit * kUnit;
        if constexpr (std::is_base_of_v<CFlatRuleContext, T>)
        {
            static_assert(sizeof(T) == sizeof(CFlatRuleContext));
            if (!recycled_.empty())
            {
                antlr4::ParserRuleContext* old = recycled_.back();
                recycled_.pop_back();
                old->~ParserRuleContext();
                return new (old) T(std::forward<Args>(args)...);
            }
        }
        Block& block = BlockWithRoom(bytes + sizeof(uint16_t));
        T* node = new (block.bytes + block.used) T(std::forward<Args>(args)...);
        auto* tree = reinterpret_cast<std::byte*>(static_cast<antlr4::tree::ParseTree*>(node));
        ++block.nodes;
        block.Position(block.nodes - 1) = static_cast<uint16_t>((tree - block.bytes) / kUnit);
        block.used += static_cast<uint32_t>(bytes);
        return node;
    }

    // The next rule context takes this one's place. It stays a valid object until then.
    void Recycle(antlr4::ParserRuleContext* node) { recycled_.push_back(node); }

    // From here to CloseBody, nodes belong to the body under `root`. A place never changes hands
    // between a body and what is outside it.
    void OpenBody(const antlr4::ParserRuleContext* root)
    {
        recycled_.clear();
        openRoot_ = root;
        open_ = { (uint32_t)bodyBlocks_.size(), 0, 0, 0 };
        if (bodyBlocks_.empty()) return;
        open_.firstBlock = (uint32_t)bodyBlocks_.size() - 1;
        open_.firstNode = bodyBlocks_.back().nodes;
        ++bodyBlocks_.back().bodies;
    }
    void CloseBody()
    {
        recycled_.clear();
        if (!bodyBlocks_.empty())
        {
            open_.lastBlock = (uint32_t)bodyBlocks_.size() - 1;
            open_.endNode = bodyBlocks_.back().nodes;
            bodies_.emplace(openRoot_, open_);
        }
        openRoot_ = nullptr;
    }
    bool InBody() const { return openRoot_ != nullptr; }
    const antlr4::ParserRuleContext* OpenRoot() const { return openRoot_; }

    bool HasBody(const antlr4::ParserRuleContext* root) const { return bodies_.contains(root); }

    // Destroys every node below `root`, which keeps its place and its tokens but has no children.
    void ReleaseBody(antlr4::ParserRuleContext* root)
    {
        auto found = bodies_.find(root);
        if (found == bodies_.end()) return;
        const Body body = found->second;
        bodies_.erase(found);
        root->children.clear();
        for (uint32_t i = body.firstBlock; i <= body.lastBlock; ++i)
        {
            BodyBlock& block = bodyBlocks_[i];
            block.Destroy(i == body.firstBlock ? body.firstNode : 0,
                          i == body.lastBlock ? body.endNode : block.nodes);
            if (--block.bodies != 0) continue;
            block.pages.Discard();
            block.bytes = nullptr;
        }
    }

private:
    static constexpr size_t kUnit = 8;
    static constexpr size_t kFirstBlock = 2048; // type spellings and other fragments stay this small
    static constexpr size_t kLargestBlock = 65536;
    static constexpr uint16_t kDestroyed = UINT16_MAX;

    struct Block
    {
        std::byte* bytes = nullptr;
        uint32_t size = 0;
        uint32_t used = 0;
        uint32_t nodes = 0;

        size_t Room() const { return size - used - nodes * sizeof(uint16_t); }
        uint16_t& Position(size_t node) const
        {
            return reinterpret_cast<uint16_t*>(bytes + size)[-1 - static_cast<ptrdiff_t>(node)];
        }
        void Destroy(uint32_t first, uint32_t end) const
        {
            for (uint32_t i = first; i < end; ++i)
            {
                uint16_t& position = Position(i);
                if (position == kDestroyed) continue;
                reinterpret_cast<antlr4::tree::ParseTree*>(bytes + position * kUnit)->~ParseTree();
                position = kDestroyed;
            }
        }
    };
    struct HeapBlock : Block { std::unique_ptr<std::byte[]> owner; };
    struct BodyBlock : Block
    {
        PageBlock pages;
        uint32_t bodies = 0; // not yet released
    };
    struct Body { uint32_t firstBlock, firstNode, lastBlock, endNode; };

    std::vector<HeapBlock> blocks_;
    std::vector<BodyBlock> bodyBlocks_;
    std::unordered_map<const antlr4::ParserRuleContext*, Body> bodies_;
    std::vector<antlr4::ParserRuleContext*> recycled_;
    const antlr4::ParserRuleContext* openRoot_ = nullptr;
    Body open_{};

    Block& BlockWithRoom(size_t bytes)
    {
        if (openRoot_ != nullptr)
        {
            if (bodyBlocks_.empty() || bodyBlocks_.back().Room() < bytes)
            {
                BodyBlock& block = bodyBlocks_.emplace_back();
                block.bytes = block.pages.Get();
                block.size = PageBlock::kSize;
                block.bodies = 1;
            }
            return bodyBlocks_.back();
        }
        if (blocks_.empty() || blocks_.back().Room() < bytes)
        {
            const size_t size = blocks_.empty() ? kFirstBlock : std::min<size_t>(blocks_.back().size * 2, kLargestBlock);
            HeapBlock& block = blocks_.emplace_back();
            block.owner = std::make_unique_for_overwrite<std::byte[]>(size);
            block.bytes = block.owner.get();
            block.size = static_cast<uint32_t>(size);
        }
        return blocks_.back();
    }
};

// Base of the generated CFlatParser (CFlat.g4 option superClass).
class CFlatParserBase : public antlr4::Parser
{
public:
    using antlr4::Parser::Parser;

    // The runtime's version, with the terminal node placed in the arena. No parser here has parse listeners.
    antlr4::Token* consume() override
    {
        if (!_buildParseTrees || !_parseListeners.empty() || _errHandler->inErrorRecoveryMode(this))
            return antlr4::Parser::consume();
        antlr4::Token* token = getCurrentToken();
        if (token->getType() != cflat::kTokenEOF) _input->consume();
        _ctx->addChild(static_cast<antlr4::tree::TerminalNode*>(
            _tracker.createInstance<antlr4::tree::TerminalNodeImpl>(token)));
        return token;
    }

    // Set before parsing a file whose function bodies are released as they are compiled.
    bool releasesBodies = false;

    void enterRule(antlr4::ParserRuleContext* level, size_t state, size_t ruleIndex) override
    {
        antlr4::Parser::enterRule(level, state, ruleIndex);
        if (releasesBodies && !_tracker.InBody() && operatorlevel::IsFunctionBody(level)) _tracker.OpenBody(level);
    }

    bool IsReleasableBody(const antlr4::ParserRuleContext* body) const { return _tracker.HasBody(body); }

    // The code of the function exists: its body leaves memory. The tokens stay.
    void ReleaseBody(antlr4::ParserRuleContext* body) { _tracker.ReleaseBody(body); }

    // Hides the runtime's version: the generated rule functions call this one. An operator level that
    // ends without an operator leaves the tree (operatorlevel).
    void exitRule()
    {
        antlr4::ParserRuleContext* level = _ctx;
        antlr4::Parser::exitRule();
        if (level == _tracker.OpenRoot()) _tracker.CloseBody();
        if (operatorlevel::keepAll || level->children.size() != 1 || level->parent == nullptr || level->exception
            || operatorlevel::Rank(level->getRuleIndex()) <= operatorlevel::kLoosestKept)
            return;
        auto* operand = level->children.front();
        auto& siblings = level->parent->children;
        if (!antlr4::RuleContext::is(*operand) || siblings.empty() || siblings.back() != level) return;
        siblings.back() = operand;
        operand->parent = level->parent;
        _tracker.Recycle(level);
    }

protected:
    // Hides the runtime's tracker: the generated rule functions create their contexts through this name.
    ParseTreeArena _tracker;
};

template <class T>
T* operatorlevel::Create(antlr4::ParserRuleContext* parent, antlr4::ParserRuleContext* operand)
{
    static std::mutex mutex;
    static ParseTreeArena arena;
    std::scoped_lock lock(mutex);
    T* level = arena.createInstance<T>(parent, operand->invokingState);
    level->children.push_back(operand);
    level->start = operand->start;
    level->stop = operand->stop;
    operand->parent = level;
    return level;
}
