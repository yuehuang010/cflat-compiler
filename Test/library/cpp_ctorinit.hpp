#pragma once
// CTORINIT: classes built from a CFlat constructor initializer list.
namespace ctorinit
{
    inline int copies = 0;
    inline int moves = 0;
    inline int live = 0;
    inline void reset() { copies = 0; moves = 0; live = 0; }
    struct Counted
    {
        int v;
        Counted() : v(0) { ++live; }
        explicit Counted(int x) : v(x) { ++live; }
        Counted(const Counted& o) : v(o.v) { ++copies; ++live; }
        Counted(Counted&& o) noexcept : v(o.v) { o.v = -1; ++moves; ++live; }
        Counted& operator=(const Counted& o) { v = o.v; ++copies; return *this; }
        ~Counted() { --live; }
    };
    struct NoDefault
    {
        int v;
        explicit NoDefault(int x) : v(x) { ++live; }
        ~NoDefault() { --live; }
    };
    struct Throwing
    {
        int v;
        Throwing() : v(0) { ++live; }
        explicit Throwing(int x) : v(x) { if (x > 100) throw x; ++live; }
        ~Throwing() { --live; }
    };
    // CTORIN2: two constructor arguments, and no copy or move to fall back on.
    struct NoCopy2
    {
        int a;
        int b;
        NoCopy2(int x, int y) : a(x), b(y) { ++live; }
        NoCopy2(const NoCopy2&) = delete;
        NoCopy2(NoCopy2&&) = delete;
        ~NoCopy2() { --live; }
    };
    inline int caught(void (*f)())
    {
        try { f(); } catch (int e) { return e; }
        return 0;
    }
}
