#pragma once
#include "platform/AntlrCompat.h"
#include <algorithm>
#include <array>
#include <istream>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>

// Source text for the lexer. ASCII text, which is nearly all of it, stays in the bytes it was read
// as, other text takes two bytes a character when it can; the runtime's stream holds four bytes per
// character and encodes each getText back to UTF-8.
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

    // Calls `visit` with the characters: a std::string_view when all are ASCII, a std::u16string_view
    // when all are in the basic multilingual plane, else a std::u32string_view.
    template <typename Visit>
    decltype(auto) WithCharacters(Visit&& visit) const
    {
        if (!bmp_.empty()) return visit(std::u16string_view(bmp_));
        return wide_.empty() ? visit(std::string_view(ascii_)) : visit(std::u32string_view(wide_));
    }

    std::string getText(const antlr4::misc::Interval& interval) override
    {
        if (interval.a < 0 || interval.b < 0 || static_cast<size_t>(interval.a) >= size()) return "";
        const size_t first = static_cast<size_t>(interval.a);
        const size_t count = std::min(static_cast<size_t>(interval.b), size() - 1) - first + 1;
        if (!extraBefore_.empty() && count != 0 && count <= size() - first)
        {
            // No multi-byte character in the blocks the span touches: its bytes are a substring.
            const uint32_t extra = extraBefore_[first / kBlock];
            if (extra == extraBefore_[(first + count - 1) / kBlock + 1])
                return utf8_.substr(first + extra, count);
        }
        return WithCharacters([&](auto text) -> std::string
        {
            if constexpr (std::is_same_v<decltype(text), std::string_view>) return ascii_.substr(first, count);
            else return Encode(text.substr(first, count));
        });
    }
    std::string toString() const override
    {
        return WithCharacters([&](auto text) -> std::string
        {
            if constexpr (std::is_same_v<decltype(text), std::string_view>) return ascii_;
            else return utf8_;
        });
    }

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
                    [](auto c, char n) { return c == static_cast<unsigned char>(n); }) != end;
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
        if (!bmp_.empty()) return bmp_[at];
        return wide_.empty() ? static_cast<unsigned char>(ascii_[at]) : wide_[at];
    }
    ssize_t mark() override { return -1; }
    void release(ssize_t) override {}
    size_t index() override { return next_; }
    void seek(size_t index) override { next_ = std::min(index, size()); }
    size_t size() override { return !bmp_.empty() ? bmp_.size() : wide_.empty() ? ascii_.size() : wide_.size(); }
    std::string getSourceName() const override
    {
        return name.empty() ? antlr4::IntStream::UNKNOWN_SOURCE_NAME : name;
    }

private:
    std::string ascii_;
    std::u16string bmp_;  // the text when it is not ASCII and every character is below U+10000
    std::u32string wide_; // the text when some character is U+10000 or above
    size_t next_ = 0;
    // For non-ASCII text: its UTF-8 bytes, and per block of kBlock characters the count of extra
    // bytes (beyond one per character) before it, with one entry past the last block.
    static constexpr size_t kBlock = 64;
    std::string utf8_;
    std::vector<uint32_t> extraBefore_;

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
            wide_ = std::u32string(); // `= {}` would keep the capacity
        }
        else if (std::all_of(wide_.begin(), wide_.end(), [](char32_t c) { return c < 0x10000; }))
        {
            bmp_.assign(wide_.begin(), wide_.end());
            wide_ = std::u32string(); // `= {}` would keep the capacity
        }
        if (ascii_.empty()) WithCharacters([&](auto text) { if constexpr (!std::is_same_v<decltype(text), std::string_view>) IndexUtf8(text); });
    }
    template <typename Char>
    void IndexUtf8(std::basic_string_view<Char> text)
    {
        utf8_ = Encode(text);
        extraBefore_.assign(text.size() / kBlock + 2, 0);
        uint32_t extra = 0;
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (i % kBlock == 0) extraBefore_[i / kBlock] = extra;
            const char32_t c = text[i];
            extra += c < 0x80 ? 0 : c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
        }
        for (size_t b = (text.size() + kBlock - 1) / kBlock; b < extraBefore_.size(); ++b) extraBefore_[b] = extra;
    }
    template <typename Char>
    static std::string Encode(std::basic_string_view<Char> text)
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
