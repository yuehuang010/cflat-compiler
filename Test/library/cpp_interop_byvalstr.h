// BYVALSTR legs: a counted C++ class held by CFlat structs that also have written constructors
// and are passed by value. Each leg pins its result and balance (no raw-byte move, every object
// destroyed) to clang++ -std=c++20 on the same program. Copy and move counts are not pinned:
// CFlat moves at the last use where clang copies.
#pragma once
#include <functional>
#include <string>
#include <memory>

namespace cppbvs
{
    inline int made = 0, copied = 0, moved = 0, destroyed = 0, bad = 0, bonus = 0;

    struct S
    {
        int v;
        S* self;
        S() : v(1), self(this) { made++; }
        S(int n) : v(n), self(this) { made++; }
        S(const S& o) : v(o.v), self(this) { copied++; }
        S(S&& o) noexcept : v(o.v), self(this) { moved++; o.v = 0; }
        S& operator=(const S& o) { v = o.v; return *this; }
        ~S() { destroyed++; if (self != this) bad++; }
        int g() const { return self == this ? v : -999; }
    };

    inline int thrower(int n) { if (n) throw 2; return 5; }
    inline int guard(int (*f)()) { try { return f(); } catch (int e) { return -e; } }
    // 1 when no object was moved by raw bytes and every object built, copied or moved was destroyed.
    inline int balanced() { return bad == 0 && made + copied + moved == destroyed ? 1 : 0; }
    inline void reset() { made = copied = moved = destroyed = bad = bonus = 0; }
}
