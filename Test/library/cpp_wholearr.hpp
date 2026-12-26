// WHOLEARR: whole fixed-array copy / move of C++ class elements, counted against the one-field struct
// clang++ -std=c++20 compiles here. St::sig() is one digit each: ctor, copy, move, copy=, move=, dtor.
#pragma once
namespace wholearr {
struct St {
    inline static int ctor = 0, copy = 0, move = 0, casg = 0, masg = 0, dtor = 0;
    static void reset() { ctor = copy = move = casg = masg = dtor = 0; }
    static int sig() { return ((((ctor * 16 + copy) * 16 + move) * 16 + casg) * 16 + masg) * 16 + dtor; }
};
struct K {
    int v;
    K() : v(0) { ++St::ctor; }
    K(const K& o) : v(o.v) { ++St::copy; }
    K(K&& o) noexcept : v(o.v) { o.v = -1; ++St::move; }
    K& operator=(const K& o) { v = o.v; ++St::casg; return *this; }
    K& operator=(K&& o) noexcept { v = o.v; o.v = -1; ++St::masg; return *this; }
    ~K() { ++St::dtor; }
};
struct W { K a[2]; };
struct R { K a[2][2]; };
inline int declCopy() { W x; x.a[1].v = 7; W y = x; return y.a[1].v * 10 + x.a[1].v; }
inline int declMove() { W x; x.a[1].v = 7; W y = static_cast<W&&>(x); return y.a[1].v; }
inline int asgCopy() { W x; x.a[1].v = 7; W y; y = x; return y.a[1].v * 10 + x.a[1].v; }
inline int asgMove() { W x; x.a[1].v = 7; W y; y = static_cast<W&&>(x); return y.a[1].v; }
inline int nested() { R x; x.a[1][1].v = 7; R y = x; R z; z = y; return z.a[1][1].v; }
}
