#pragma once

#include <concepts>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(_MSC_VER)
#define CFLAT_COLDFIELD_NOINLINE __declspec(noinline)
#elif defined(__clang__) || defined(__GNUC__)
#define CFLAT_COLDFIELD_NOINLINE __attribute__((noinline, cold))
#else
#define CFLAT_COLDFIELD_NOINLINE
#endif

// Out of line but not cold: a field that is set reaches these on every copy of its struct.
#if defined(_MSC_VER)
#define CFLAT_COLDFIELD_OUTOFLINE __declspec(noinline)
#elif defined(__clang__) || defined(__GNUC__)
#define CFLAT_COLDFIELD_OUTOFLINE __attribute__((noinline))
#else
#define CFLAT_COLDFIELD_OUTOFLINE
#endif

namespace coldfield_detail
{
    template<class T>
    bool IsEmptyValue(const T& value)
    {
        if constexpr (requires { { value.empty() } -> std::convertible_to<bool>; })
            return value.empty();
        else if constexpr (requires { { value.IsColdFieldDefault() } -> std::convertible_to<bool>; })
            return value.IsColdFieldDefault();
        else
            return false;
    }
}

template<class T>
class ColdField
{
public:
    using value_type = T;

    ColdField() noexcept : value_(nullptr) {}

    ColdField(const ColdField& other)
        : value_(other.HasValue() ? CopyValue(*other.value_) : nullptr) {}

    ColdField(ColdField&& other) noexcept
        : value_(std::exchange(other.value_, nullptr)) {}

    template<class U>
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && std::constructible_from<T, U&&>)
    ColdField(U&& value)
        : value_(coldfield_detail::IsEmptyValue(value)
            ? nullptr : MoveValue(T(std::forward<U>(value)))) {}

    ~ColdField()
    {
        if (value_ != nullptr) DestroyValue(value_);
    }

    // Both empty is the common case: a no-op, kept inline so a struct copy does not call per field.
    ColdField& operator=(const ColdField& other)
    {
        if (value_ == nullptr && other.value_ == nullptr) return *this;
        return CopyAssignSlow(other);
    }

    ColdField& operator=(ColdField&& other) noexcept(
        std::is_nothrow_move_assignable_v<T> && std::is_nothrow_default_constructible_v<T>)
    {
        if (value_ == nullptr && other.value_ == nullptr) return *this;
        return MoveAssignSlow(std::move(other));
    }

private:
    CFLAT_COLDFIELD_OUTOFLINE ColdField& CopyAssignSlow(const ColdField& other)
    {
        if (this == &other) return *this;
        if (other.value_ == nullptr)
        {
            if (value_ != nullptr) *value_ = T{};
        }
        else if (value_ == nullptr)
            value_ = CopyValue(*other.value_);
        else
            *value_ = *other.value_;
        return *this;
    }

    CFLAT_COLDFIELD_OUTOFLINE ColdField& MoveAssignSlow(ColdField&& other) noexcept(
        std::is_nothrow_move_assignable_v<T> && std::is_nothrow_default_constructible_v<T>)
    {
        if (this == &other) return *this;
        if (other.value_ == nullptr)
        {
            if (value_ != nullptr) *value_ = T{};
        }
        else if (value_ == nullptr)
            value_ = std::exchange(other.value_, nullptr);
        else
        {
            *value_ = std::move(*other.value_);
            DestroyValue(other.value_);
            other.value_ = nullptr;
        }
        return *this;
    }

public:
    template<class U>
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && std::constructible_from<T, U&&>)
    ColdField& operator=(U&& value)
    {
        // A disengaged field takes an lvalue T straight to the heap, with no intermediate copy.
        if constexpr (std::is_same_v<std::remove_cvref_t<U>, T> && std::is_lvalue_reference_v<U>)
        {
            if (value_ == nullptr)
            {
                if (!coldfield_detail::IsEmptyValue(value)) value_ = CopyValue(value);
                return *this;
            }
        }
        T converted(std::forward<U>(value));
        if (value_ == nullptr)
        {
            if (!coldfield_detail::IsEmptyValue(converted))
                value_ = MoveValue(std::move(converted));
        }
        else
            *value_ = std::move(converted);
        return *this;
    }

    const T& get() const noexcept
    {
        if (value_ != nullptr) return *value_;
        static const T empty{};
        return empty;
    }

    bool engaged() const noexcept { return value_ != nullptr; }
    // Writes one member of T. Writing the value an unallocated T already reads as allocates nothing.
    template <class M, class V>
    void assign(M T::* member, V&& value)
    {
        if (value_ == nullptr && get().*member == value) return;
        mut().*member = std::forward<V>(value);
    }

    T& mut()
    {
        if (value_ == nullptr) value_ = MakeDefaultValue();
        return *value_;
    }

    operator const T&() const noexcept { return get(); }

    bool empty() const requires requires(const T& value) { value.empty(); }
    {
        return get().empty();
    }

    auto size() const requires requires(const T& value) { value.size(); }
    {
        return get().size();
    }

    auto length() const requires requires(const T& value) { value.length(); }
    {
        return get().length();
    }

    auto c_str() const requires requires(const T& value) { value.c_str(); }
    {
        return get().c_str();
    }

    auto data() const requires requires(const T& value) { value.data(); }
    {
        return get().data();
    }

    auto data() requires requires(T& value) { value.data(); }
    {
        return mut().data();
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.find(std::forward<Args>(args)...); }
    auto find(Args&&... args) const
    {
        return get().find(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.find(std::forward<Args>(args)...); }
    auto find(Args&&... args)
    {
        using Result = decltype(std::declval<T&>().find(std::forward<Args>(args)...));
        if (value_ == nullptr)
        {
            if constexpr (std::is_integral_v<Result>)
                return get().find(std::forward<Args>(args)...);
            else
                return Result{};
        }
        return value_->find(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.rfind(std::forward<Args>(args)...); }
    auto rfind(Args&&... args) const
    {
        return get().rfind(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.substr(std::forward<Args>(args)...); }
    auto substr(Args&&... args) const
    {
        return get().substr(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.compare(std::forward<Args>(args)...); }
    auto compare(Args&&... args) const
    {
        return get().compare(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.starts_with(std::forward<Args>(args)...); }
    auto starts_with(Args&&... args) const
    {
        return get().starts_with(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.ends_with(std::forward<Args>(args)...); }
    auto ends_with(Args&&... args) const
    {
        return get().ends_with(std::forward<Args>(args)...);
    }

    template<class Index>
        requires requires(const T& value, Index&& index) { value[std::forward<Index>(index)]; }
    decltype(auto) operator[](Index&& index) const
    {
        return get()[std::forward<Index>(index)];
    }

    template<class Index>
        requires requires(T& value, Index&& index) { value[std::forward<Index>(index)]; }
    decltype(auto) operator[](Index&& index)
    {
        return mut()[std::forward<Index>(index)];
    }

    decltype(auto) front() const requires requires(const T& value) { value.front(); }
    {
        return get().front();
    }

    decltype(auto) front() requires requires(T& value) { value.front(); }
    {
        return mut().front();
    }

    decltype(auto) back() const requires requires(const T& value) { value.back(); }
    {
        return get().back();
    }

    decltype(auto) back() requires requires(T& value) { value.back(); }
    {
        return mut().back();
    }

    auto begin() const requires requires(const T& value) { value.begin(); }
    {
        return get().begin();
    }

    auto begin() requires requires(T& value) { value.begin(); }
    {
        using Iterator = typename T::iterator;
        return value_ == nullptr ? Iterator{} : value_->begin();
    }

    auto end() const requires requires(const T& value) { value.end(); }
    {
        return get().end();
    }

    auto end() requires requires(T& value) { value.end(); }
    {
        using Iterator = typename T::iterator;
        return value_ == nullptr ? Iterator{} : value_->end();
    }

    auto cbegin() const requires requires(const T& value) { value.cbegin(); }
    {
        return get().cbegin();
    }

    auto cend() const requires requires(const T& value) { value.cend(); }
    {
        return get().cend();
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.push_back(std::forward<Args>(args)...); }
    decltype(auto) push_back(Args&&... args)
    {
        return mut().push_back(std::forward<Args>(args)...);
    }

    template<class U = T>
        requires requires(U& value, const typename U::value_type& item) { value.push_back(item); }
    decltype(auto) push_back(const typename U::value_type& item)
    {
        return mut().push_back(item);
    }

    template<class U = T>
        requires requires(U& value, typename U::value_type&& item) { value.push_back(std::move(item)); }
    decltype(auto) push_back(typename U::value_type&& item)
    {
        return mut().push_back(std::move(item));
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.emplace_back(std::forward<Args>(args)...); }
    decltype(auto) emplace_back(Args&&... args)
    {
        return mut().emplace_back(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.insert(std::forward<Args>(args)...); }
    decltype(auto) insert(Args&&... args)
    {
        return mut().insert(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.erase(std::forward<Args>(args)...); }
    decltype(auto) erase(Args&&... args)
    {
        return mut().erase(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.contains(std::forward<Args>(args)...); }
    auto contains(Args&&... args) const
    {
        return get().contains(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(const T& value, Args&&... args) { value.count(std::forward<Args>(args)...); }
    auto count(Args&&... args) const
    {
        return get().count(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.resize(std::forward<Args>(args)...); }
    decltype(auto) resize(Args&&... args)
    {
        return mut().resize(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.reserve(std::forward<Args>(args)...); }
    decltype(auto) reserve(Args&&... args)
    {
        return mut().reserve(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.assign(std::forward<Args>(args)...); }
    decltype(auto) assign(Args&&... args)
    {
        return mut().assign(std::forward<Args>(args)...);
    }

    template<class... Args>
        requires requires(T& value, Args&&... args) { value.append(std::forward<Args>(args)...); }
    decltype(auto) append(Args&&... args)
    {
        return mut().append(std::forward<Args>(args)...);
    }

    template<class U>
        requires requires(T& value, U&& other) { value += std::forward<U>(other); }
    ColdField& operator+=(U&& other)
    {
        mut() += std::forward<U>(other);
        return *this;
    }

    void clear() requires requires(T& value) { value.clear(); }
    {
        if (value_ != nullptr) value_->clear();
    }

    friend bool operator==(const ColdField& left, const ColdField& right)
        requires requires(const T& a, const T& b) { a == b; }
    {
        return left.get() == right.get();
    }

    template<class U>
    friend bool operator==(const ColdField& left, const U& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const T& a, const U& b) { a == b; })
    {
        return left.get() == right;
    }

    template<class U>
    friend bool operator==(const U& left, const ColdField& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const U& a, const T& b) { a == b; })
    {
        return left == right.get();
    }

    friend bool operator!=(const ColdField& left, const ColdField& right)
        requires requires(const T& a, const T& b) { a != b; }
    {
        return left.get() != right.get();
    }

    template<class U>
    friend bool operator!=(const ColdField& left, const U& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const T& a, const U& b) { a != b; })
    {
        return left.get() != right;
    }

    template<class U>
    friend bool operator!=(const U& left, const ColdField& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const U& a, const T& b) { a != b; })
    {
        return left != right.get();
    }

    friend bool operator<(const ColdField& left, const ColdField& right)
        requires requires(const T& a, const T& b) { a < b; }
    {
        return left.get() < right.get();
    }

    template<class U>
    friend bool operator<(const ColdField& left, const U& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const T& a, const U& b) { a < b; })
    {
        return left.get() < right;
    }

    template<class U>
    friend bool operator<(const U& left, const ColdField& right)
        requires (!std::same_as<std::remove_cvref_t<U>, ColdField>
            && requires(const U& a, const T& b) { a < b; })
    {
        return left < right.get();
    }

private:
    // A cleared field keeps its allocation; a copy of it does not need one.
    bool HasValue() const
    {
        if (value_ == nullptr) return false;
        if constexpr (requires(const T& v) { { v.empty() } -> std::convertible_to<bool>; }) return !value_->empty();
        else return true;
    }

    static CFLAT_COLDFIELD_NOINLINE T* MakeDefaultValue() { return new T{}; }
    static CFLAT_COLDFIELD_NOINLINE T* CopyValue(const T& value) { return new T(value); }
    static CFLAT_COLDFIELD_NOINLINE T* MoveValue(T&& value) { return new T(std::move(value)); }
    static CFLAT_COLDFIELD_NOINLINE void DestroyValue(T* value) { delete value; }

    T* value_;
};

inline std::string operator+(const ColdField<std::string>& left, const ColdField<std::string>& right)
{
    return left.get() + right.get();
}

inline std::string operator+(const ColdField<std::string>& left, const std::string& right)
{
    return left.get() + right;
}

inline std::string operator+(const std::string& left, const ColdField<std::string>& right)
{
    return left + right.get();
}

inline std::string operator+(const ColdField<std::string>& left, const char* right)
{
    return left.get() + right;
}

inline std::string operator+(const char* left, const ColdField<std::string>& right)
{
    return std::string(left) + right.get();
}

inline std::string operator+(const ColdField<std::string>& left, std::string_view right)
{
    return left.get() + std::string(right);
}

inline std::string operator+(std::string_view left, const ColdField<std::string>& right)
{
    return std::string(left) + right.get();
}

#undef CFLAT_COLDFIELD_NOINLINE
#undef CFLAT_COLDFIELD_OUTOFLINE

namespace std
{
    template<class CharT>
    struct formatter<::ColdField<std::basic_string<CharT>>, CharT>
        : formatter<std::basic_string<CharT>, CharT>
    {
        template<class FormatContext>
        auto format(const ::ColdField<std::basic_string<CharT>>& value, FormatContext& context) const
        {
            return formatter<std::basic_string<CharT>, CharT>::format(value.get(), context);
        }
    };

    template<class T>
    struct hash<::ColdField<T>>
    {
        size_t operator()(const ::ColdField<T>& value) const
            noexcept(noexcept(hash<T>{}(value.get())))
        {
            return hash<T>{}(value.get());
        }
    };
}
