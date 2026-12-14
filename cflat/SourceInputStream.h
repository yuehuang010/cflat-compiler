#pragma once
#include "platform/AntlrCompat.h"
#include <algorithm>
#include <array>
#include <istream>
#include <string>
#include <string_view>

// Source text for the lexer. ASCII text, which is nearly all of it, stays in the bytes it was read
// as; the runtime's stream holds four bytes per character and encodes each getText back to UTF-8.
class SourceInputStream final : public antlr4::CharStream
{
public:
    std::string name; // the path getSourceName reports

    SourceInputStream() = default;
    explicit SourceInputStream(std::string_view text) { Load(std::string(text)); }
    explicit SourceInputStream(std::istream& stream)
    {
        std::string text;
        std::array<char, 16384> block;
        while (stream.good())
        {
            stream.read(block.data(), block.size());
            text.append(block.data(), static_cast<size_t>(stream.gcount()));
        }
        Load(std::move(text));
    }

    // Calls `visit` with the characters, as a std::string_view when all are ASCII or else as a std::u32string_view.
    template <typename Visit>
    decltype(auto) WithCharacters(Visit&& visit) const
    {
        return wide_.empty() ? visit(std::string_view(ascii_)) : visit(std::u32string_view(wide_));
    }

    std::string getText(const antlr4::misc::Interval& interval) override
    {
        if (interval.a < 0 || interval.b < 0 || static_cast<size_t>(interval.a) >= size()) return "";
        const size_t first = static_cast<size_t>(interval.a);
        const size_t count = std::min(static_cast<size_t>(interval.b), size() - 1) - first + 1;
        return wide_.empty() ? ascii_.substr(first, count) : Encode(std::u32string_view(wide_).substr(first, count));
    }
    std::string toString() const override { return wide_.empty() ? ascii_ : Encode(wide_); }

    // True when the characters first..last (both included) contain the ASCII text `needle`.
    bool Contains(size_t first, size_t last, std::string_view needle) const
    {
        return WithCharacters([&](auto text)
        {
            const auto begin = text.begin() + std::min(first, text.size());
            const auto end = text.begin() + std::min(last + 1, text.size());
            if constexpr (std::is_same_v<decltype(text), std::string_view>)
                return begin < end && std::string_view(begin, end).find(needle) != std::string_view::npos;
            else
                return begin < end && std::search(begin, end, needle.begin(), needle.end(),
                    [](char32_t c, char n) { return c == static_cast<unsigned char>(n); }) != end;
        });
    }

    void consume() override
    {
        if (next_ >= size()) throw antlr4::IllegalStateException("cannot consume EOF");
        ++next_;
    }
    size_t LA(ssize_t i) override
    {
        if (i == 0) return 0;
        const ssize_t at = static_cast<ssize_t>(next_) + (i < 0 ? i : i - 1);
        if (at < 0 || at >= static_cast<ssize_t>(size())) return cflat::kTokenEOF;
        return wide_.empty() ? static_cast<unsigned char>(ascii_[at]) : wide_[at];
    }
    ssize_t mark() override { return -1; }
    void release(ssize_t) override {}
    size_t index() override { return next_; }
    void seek(size_t index) override { next_ = std::min(index, size()); }
    size_t size() override { return wide_.empty() ? ascii_.size() : wide_.size(); }
    std::string getSourceName() const override
    {
        return name.empty() ? antlr4::IntStream::UNKNOWN_SOURCE_NAME : name;
    }

private:
    std::string ascii_;
    std::u32string wide_; // empty when the text is ASCII
    size_t next_ = 0;

    // The runtime's stream, for its decoding (byte order mark, refusal of bad UTF-8).
    struct Decoder : antlr4::ANTLRInputStream
    {
        explicit Decoder(const std::string& text) : antlr4::ANTLRInputStream(text) {}
        std::u32string Take() { return std::move(_data); }
    };

    void Load(std::string text)
    {
        if (std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
        {
            text.shrink_to_fit();
            ascii_ = std::move(text);
            return;
        }
        wide_ = Decoder(text).Take();
        if (std::all_of(wide_.begin(), wide_.end(), [](char32_t c) { return c < 0x80; }))
        {
            // Only a byte order mark was not ASCII.
            ascii_.assign(wide_.begin(), wide_.end());
            wide_ = {};
        }
    }
    static std::string Encode(std::u32string_view text)
    {
        // A non-ASCII file is still ASCII in nearly every token.
        char32_t bits = 0;
        for (const char32_t c : text) bits |= c;
        if (bits < 0x80)
        {
            std::string plain(text.size(), '\0');
            for (size_t i = 0; i < text.size(); ++i) plain[i] = static_cast<char>(text[i]);
            return plain;
        }
        std::string out;
        out.reserve(text.size());
        for (const char32_t c : text)
        {
            if (c < 0x80) out += static_cast<char>(c);
            else if (c < 0x800) { out += static_cast<char>(0xC0 | c >> 6); out += static_cast<char>(0x80 | (c & 0x3F)); }
            else if (c < 0x10000)
            {
                out += static_cast<char>(0xE0 | c >> 12);
                out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
                out += static_cast<char>(0x80 | (c & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xF0 | c >> 18);
                out += static_cast<char>(0x80 | (c >> 12 & 0x3F));
                out += static_cast<char>(0x80 | (c >> 6 & 0x3F));
                out += static_cast<char>(0x80 | (c & 0x3F));
            }
        }
        return out;
    }
};
