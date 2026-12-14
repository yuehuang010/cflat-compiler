#pragma once
#include <CFlatLexer.h>
#include <CommonTokenStream.h>
#include "SourceInputStream.h"
#include <array>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

// What the runtime's CommonToken holds, in 40 bytes instead of 104. Indexes and lines are 32 bits,
// where the largest value stands for the runtime's "invalid" (all ones). The text comes from the
// lexer's input: every lexer is declared before its token stream, so it outlives its tokens.
class CompactToken final : public antlr4::WritableToken
{
public:
    CompactToken(antlr4::TokenSource* source, size_t type, size_t channel,
                 size_t start, size_t stop, size_t line, size_t column)
        : source_(source), start_(Narrow(start)), stop_(Narrow(stop)), line_(Narrow(line)),
          column_(Narrow(column)), type_(static_cast<int16_t>(type)), channel_(static_cast<uint16_t>(channel)) {}

    std::string getText() const override
    {
        // Only SourceLexer makes these, over a SourceInputStream: size() and getText() bind directly.
        auto* input = static_cast<SourceInputStream*>(getInputStream());
        const size_t size = input->size();
        return start_ < size && stop_ < size ? input->getText(antlr4::misc::Interval(getStartIndex(), getStopIndex()))
                                             : "<EOF>";
    }
    size_t getType() const override { return static_cast<size_t>(static_cast<ssize_t>(type_)); }
    size_t getLine() const override { return Widen(line_); }
    size_t getCharPositionInLine() const override { return Widen(column_); }
    size_t getChannel() const override { return channel_; }
    size_t getTokenIndex() const override { return Widen(index_); }
    size_t getStartIndex() const override { return Widen(start_); }
    size_t getStopIndex() const override { return Widen(stop_); }
    antlr4::TokenSource* getTokenSource() const override { return source_; }
    antlr4::CharStream* getInputStream() const override { return source_->getInputStream(); }
    std::string toString() const override
    {
        return antlr4::CommonToken(const_cast<CompactToken*>(this)).toString();
    }

    void setText(const std::string&) override
    {
        throw antlr4::UnsupportedOperationException("a source token has the text of its source");
    }
    void setType(size_t type) override { type_ = static_cast<int16_t>(type); }
    void setLine(size_t line) override { line_ = Narrow(line); }
    void setCharPositionInLine(size_t column) override { column_ = Narrow(column); }
    void setChannel(size_t channel) override { channel_ = static_cast<uint16_t>(channel); }
    void setTokenIndex(size_t index) override { index_ = Narrow(index); }

private:
    static constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();
    static uint32_t Narrow(size_t value) { return value >= kInvalid ? kInvalid : static_cast<uint32_t>(value); }
    static size_t Widen(uint32_t value) { return value == kInvalid ? INVALID_INDEX : value; }

    antlr4::TokenSource* source_;
    uint32_t start_, stop_, line_, column_;
    uint32_t index_ = kInvalid;
    int16_t type_; // -1: end of file
    uint16_t channel_;
};
static_assert(sizeof(CompactToken) <= 40);

/*
 * ANTLR's lexer simulator finds each transition in a hash map behind a shared lock and makes a
 * token for every run of blanks. This one walks a flat [state][character] table and skips blanks
 * and newlines, which no parser or analysis reads (comments stay: the language server shows them).
 *
 * The table starts empty. A character it has no entry for sends the whole token to ANTLR, and the
 * transitions ANTLR cached for that token are then copied in. ANTLR caches none whose outcome
 * depends on a predicate (raw strings), so those tokens, like non-ASCII ones, always go to ANTLR.
 */
class TableLexerATNSimulator final : public antlr4::atn::LexerATNSimulator
{
    using Base = antlr4::atn::LexerATNSimulator;

public:
    TableLexerATNSimulator(antlr4::Lexer* lexer, Base& old)
        : Base(lexer, old.atn, old._decisionToDFA, old.getSharedContextCache()), start_(StartState()) {}

    size_t match(antlr4::CharStream* input, size_t mode) override
    {
        return static_cast<SourceInputStream*>(input)->WithCharacters(
            [&](auto text) { return Match(input, mode, text); });
    }

private:
    template <typename Text>
    size_t Match(antlr4::CharStream* input, size_t mode, const Text text)
    {
        Table& table = ThreadTable();
        const size_t start = input->index();
        if (mode == 0)
        {
            size_t state = 0;
            size_t end = 0;
            size_t accepted = 0;
            for (size_t i = start; ; ++i)
            {
                if (i >= text.size() || Code(text[i]) >= kCharacters) { accepted = 0; break; }
                const uint16_t next = table.rows[state][Code(text[i])];
                if (next == kUnknown) { accepted = 0; break; }
                if (next == kNone) break;
                state = next;
                if (table.accepts[state].type != 0) { accepted = state; end = i + 1; }
            }
            if (accepted != 0)
            {
                _mode = mode;
                _startIndex = start;
                for (size_t i = start; i < end; ++i)
                {
                    if (Code(text[i]) == '\n') { ++_line; _charPositionInLine = 0; }
                    else ++_charPositionInLine;
                }
                const Accept& accept = table.accepts[accepted];
                input->seek(end);
                if (accept.type == CFlatLexer::Whitespace || accept.type == CFlatLexer::Newline)
                    return antlr4::Lexer::SKIP;
                if (accept.actions != nullptr) accept.actions->execute(_recog, input, start);
                return accept.type;
            }
        }
        const size_t type = Base::match(input, mode);
        if (mode == 0) Learn(table, text, start);
        return type == CFlatLexer::Whitespace || type == CFlatLexer::Newline ? antlr4::Lexer::SKIP : type;
    }

    static uint32_t Code(char c) { return static_cast<unsigned char>(c); }
    static uint32_t Code(char16_t c) { return c; }
    static uint32_t Code(char32_t c) { return c; }

    static constexpr size_t kCharacters = 128;
    static constexpr uint16_t kUnknown = 0;  // state 0 is the start, which no transition reaches
    static constexpr uint16_t kNone = std::numeric_limits<uint16_t>::max();

    struct Accept
    {
        size_t type = 0; // 0: not an accept state
        std::shared_ptr<const antlr4::atn::LexerActionExecutor> actions;
    };
    struct Table
    {
        std::vector<std::array<uint16_t, kCharacters>> rows{ 1 };
        std::vector<Accept> accepts{ 1 };
        std::unordered_map<const antlr4::dfa::DFAState*, uint16_t> numbers;
    };

    // Per thread, like ANTLR's DFA shared by every file; states of that DFA are never freed.
    static Table& ThreadTable()
    {
        static thread_local Table table;
        return table;
    }

    // ANTLR creates the start state of the process-wide DFA on first use, under a lock it keeps
    // private. Made here before any lexer of this kind runs, so reading it needs no lock.
    static antlr4::dfa::DFAState* StartState()
    {
        static antlr4::dfa::DFAState* const start = []
        {
            antlr4::ANTLRInputStream blank(" ");
            CFlatLexer lexer(&blank);
            lexer.nextToken();
            return lexer.getInterpreter<Base>()->_decisionToDFA[0].s0;
        }();
        return start;
    }

    antlr4::dfa::DFAState* const start_;

    template <typename Text>
    void Learn(Table& table, const Text text, size_t start)
    {
        antlr4::dfa::DFAState* from = start_;
        uint16_t number = 0;
        for (size_t i = start; from != nullptr && i < text.size() && Code(text[i]) < kCharacters; ++i)
        {
            antlr4::dfa::DFAState* to = getExistingTargetState(from, Code(text[i]));
            if (to == nullptr) return;
            if (to == ERROR.get()) { table.rows[number][Code(text[i])] = kNone; return; }
            const auto [known, added] = table.numbers.try_emplace(to, static_cast<uint16_t>(table.rows.size()));
            if (added)
            {
                if (table.rows.size() == kNone) { table.numbers.erase(known); return; }
                table.rows.emplace_back();
                table.accepts.push_back(to->isAcceptState
                    ? Accept{ to->prediction, to->lexerActionExecutor } : Accept{});
            }
            table.rows[number][Code(text[i])] = known->second;
            number = known->second;
            from = to;
        }
    }
};

// The lexer of every source and source fragment. `input` must be a SourceInputStream.
class SourceLexer final : public CFlatLexer
{
public:
    explicit SourceLexer(SourceInputStream* input) : CFlatLexer(input)
    {
        auto* old = getInterpreter<antlr4::atn::LexerATNSimulator>();
        auto* replacement = new TableLexerATNSimulator(this, *old);
        setInterpreter(replacement); // owned by the lexer, which frees the old one
    }

    using CFlatLexer::emit;
    antlr4::Token* emit() override
    {
        return Emit(type, channel, tokenStartCharIndex, getCharIndex() - 1, tokenStartLine, tokenStartCharPositionInLine);
    }
    antlr4::Token* emitEOF() override
    {
        return Emit(cflat::kTokenEOF, antlr4::Token::DEFAULT_CHANNEL, _input->index(), _input->index() - 1,
                    getLine(), getCharPositionInLine());
    }

private:
    antlr4::Token* Emit(size_t tokenType, size_t tokenChannel, size_t start, size_t stop, size_t line, size_t column)
    {
        emit(std::make_unique<CompactToken>(this, tokenType, tokenChannel, start, stop, line, column));
        return token.get();
    }
};

// The token stream over a SourceLexer. Its buffer is sized from the source once, and each token gets
// its index without the runtime's per-token dynamic_cast: a SourceLexer emits only CompactToken.
class SourceTokenStream final : public antlr4::CommonTokenStream
{
public:
    explicit SourceTokenStream(SourceLexer* lexer) : antlr4::CommonTokenStream(lexer) {}

protected:
    size_t fetch(size_t n) override
    {
        if (_fetchedEOF) return 0;
        if (_tokens.empty()) _tokens.reserve(_tokenSource->getInputStream()->size() / 4 + 16);
        for (size_t i = 0; i < n; ++i)
        {
            std::unique_ptr<antlr4::Token> token(_tokenSource->nextToken());
            static_cast<CompactToken*>(token.get())->setTokenIndex(_tokens.size());
            const bool eof = token->getType() == cflat::kTokenEOF;
            _tokens.push_back(std::move(token));
            if (eof)
            {
                _fetchedEOF = true;
                return i + 1;
            }
        }
        return n;
    }
};
