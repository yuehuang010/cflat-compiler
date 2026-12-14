#pragma once

#include <atomic>
#include <memory>
#include <utility>

template<class T>
class SharedField
{
public:
    SharedField() noexcept = default;
    SharedField(const SharedField&) noexcept = default;
    SharedField(SharedField&&) noexcept = default;
    SharedField& operator=(const SharedField&) noexcept = default;
    SharedField& operator=(SharedField&&) noexcept = default;

    SharedField(const T& value) : value_(std::make_shared<T>(value)) {}
    SharedField(T&& value) : value_(std::make_shared<T>(std::move(value))) {}

    SharedField& operator=(const T& value)
    {
        value_ = std::make_shared<T>(value);
        return *this;
    }

    SharedField& operator=(T&& value)
    {
        value_ = std::make_shared<T>(std::move(value));
        return *this;
    }

    const T& get() const noexcept
    {
        if (value_) return *value_;
        static const T empty{};
        return empty;
    }

    T& mut()
    {
        if (!value_)
            value_ = std::make_shared<T>();
        else if (value_.use_count() != 1)
            value_ = std::make_shared<T>(*value_);
        else
            std::atomic_thread_fence(std::memory_order_acquire);
        return *value_;
    }

    operator const T&() const noexcept { return get(); }
    const T* operator->() const noexcept { return &get(); }

    auto begin() const { return get().begin(); }
    auto end() const { return get().end(); }
    auto size() const { return get().size(); }
    auto empty() const { return get().empty(); }

    template<class Index>
    decltype(auto) operator[](Index&& index) const
    {
        return get()[std::forward<Index>(index)];
    }

    decltype(auto) front() const { return get().front(); }
    decltype(auto) back() const { return get().back(); }

private:
    std::shared_ptr<T> value_;
};

// Keeps a list alive across a loop whose body may store the record again and drop its last owner.
template<class T>
SharedField<T> Pin(const SharedField<T>& field) noexcept { return field; }
