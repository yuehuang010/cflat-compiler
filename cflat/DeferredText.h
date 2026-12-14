#pragma once

#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

// Text made on first use: for a name only a diagnostic shows, whose spelling is costly.
class DeferredText
{
public:
    explicit DeferredText(std::function<std::string()> make) : make_(std::move(make)) {}
    DeferredText(const DeferredText&) = delete;
    DeferredText& operator=(const DeferredText&) = delete;

    const std::string& get() const
    {
        if (!text_) text_ = make_();
        return *text_;
    }
    operator const std::string&() const { return get(); }
    bool starts_with(std::string_view prefix) const { return get().starts_with(prefix); }
    friend bool operator==(const DeferredText& left, const std::string& right) { return left.get() == right; }

private:
    std::function<std::string()> make_;
    mutable std::optional<std::string> text_;
};

template <> struct std::formatter<DeferredText> : std::formatter<std::string>
{
    auto format(const DeferredText& text, auto& context) const
    { return std::formatter<std::string>::format(text.get(), context); }
};
