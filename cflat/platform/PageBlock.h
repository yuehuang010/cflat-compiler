#pragma once
#include <cstddef>
#include <utility>

/*
 * Pages straight from the system, for memory that is handed back in the middle of a compile.
 * Discard() returns the memory but keeps the address range taken: nothing else is ever placed
 * there, and a stale pointer into it faults instead of reading another object.
 */
class PageBlock
{
public:
    static constexpr size_t kSize = 65536; // Windows reserves in these units

    PageBlock();
    ~PageBlock();
    PageBlock(PageBlock&& other) noexcept : bytes_(std::exchange(other.bytes_, nullptr)) {}
    PageBlock& operator=(PageBlock&& other) noexcept
    {
        std::swap(bytes_, other.bytes_);
        return *this;
    }

    std::byte* Get() const { return bytes_; }
    void Discard();

private:
    std::byte* bytes_ = nullptr;
};
