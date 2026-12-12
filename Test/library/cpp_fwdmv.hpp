#pragma once
#include <cstdio>
#include <initializer_list>
#include <type_traits>
namespace cpp_fwdmv {
inline int fbox_ctor = 0, fbox_copy = 0, fbox_move = 0;
inline int fbox_assign = 0, fbox_move_assign = 0, fbox_dtor = 0;
inline int fbox_tracked_dtor = 0, fbox_moved_tracked_dtor = 0;
struct FBox {
    int v;
    bool tracked;
    bool moved;
    FBox(int x, int watch = 0) : v(x), tracked(watch != 0), moved(false) { ++fbox_ctor; }
    FBox(const FBox& x) : v(x.v), tracked(false), moved(false) { ++fbox_copy; }
    FBox(FBox&& x) noexcept : v(x.v), tracked(false), moved(false) { ++fbox_move; x.v = -1; x.moved = true; }
    FBox& operator=(const FBox& x) { ++fbox_assign; v = x.v; moved = false; return *this; }
    FBox& operator=(FBox&& x) noexcept { ++fbox_move_assign; v = x.v; moved = false; x.v = -1; x.moved = true; return *this; }
    ~FBox() { ++fbox_dtor; if (tracked) { ++fbox_tracked_dtor; if (moved) ++fbox_moved_tracked_dtor; } }
};
// Counter by index: 0 ctor, 1 copy, 2 move, 3 copy assign, 4 move assign, 5 dtor, 6 tracked dtor, 7 moved tracked dtor.
inline int fbox_get(int k)
{
    const int counts[8] = { fbox_ctor, fbox_copy, fbox_move, fbox_assign, fbox_move_assign, fbox_dtor, fbox_tracked_dtor, fbox_moved_tracked_dtor };
    return counts[k];
}
inline void fbox_reset() { fbox_ctor=fbox_copy=fbox_move=fbox_assign=fbox_move_assign=fbox_dtor=fbox_tracked_dtor=fbox_moved_tracked_dtor=0; }
inline void fbox_print_counts() { std::printf("counts=%d,%d,%d,%d,%d,%d,%d,%d\\n", fbox_ctor,fbox_copy,fbox_move,fbox_assign,fbox_move_assign,fbox_dtor,fbox_tracked_dtor,fbox_moved_tracked_dtor); }
struct FVal { int v; template <class T> FVal(T t) : v(104) {} };
struct FValIL { int v; template <class T> FValIL(T t, std::initializer_list<int>) : v(206) {} };
struct FRef { int v; template <class T> FRef(const T& t) : v(304) {} };
struct FRefIL { int v; template <class T> FRefIL(const T& t, std::initializer_list<int>) : v(406) {} };
struct FFwd { int v; template <class T> FFwd(T&& t) : v(504) {} };
struct FFwdIL { int v; template <class T> FFwdIL(T&& t, std::initializer_list<int>) : v(606) {} };
}
namespace cpp_fwdmv {
inline int takeBox(FBox b) { return b.v; }
}
namespace cpp_fwdmv {
struct FMoveOnly {
    int v;
    FMoveOnly(int x) : v(x) {}
    FMoveOnly(const FMoveOnly&) = delete;
    FMoveOnly(FMoveOnly&& x) noexcept : v(x.v) { x.v = -1; }
    ~FMoveOnly() {}
};
inline int takeMoveOnly(FMoveOnly x) { return x.v; }
}
