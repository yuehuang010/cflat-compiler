// CFlat closures taking or returning a C++ class by value: each shape has its own C++ ABI form.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <utility>
namespace cbv {
struct C3 { char a, b, c; };
struct S8 { int a, b; };
struct S16 { long long a, b; };
struct S24 { long long a, b, c; };
struct S40 { long long a, b, c, d, e; };
struct F2 { float x, y; };
struct Mix { int i; float f; };
struct alignas(16) Wide { long long a, b; };
struct alignas(16) WideFloats { float a, b, c, d; };
struct Empty {};
struct Tracked {
    inline static int live = 0;
    inline static int made = 0;
    int a, b;
    Tracked(int x, int y) : a(x), b(y) { ++live; ++made; }
    Tracked(const Tracked& o) : a(o.a), b(o.b) { ++live; ++made; }
    ~Tracked() { --live; }
};
inline int tracked_live() { return Tracked::live; }
inline int tracked_made() { return Tracked::made; }
template <class F, class A> void twice(F f, A a) { f(a); f(a); }
template <class F, class A> void one(F f, A a, int k) { f(a, k); }
template <class F, class A, class B> void two(F f, A a, B b, int k) { f(a, b, k); }
template <class F, class A> auto result(F f, A a) { return f(a); }
template <class F, class A, class B> auto result2(F f, A a, B b) { return f(a, b); }
template <class F, class A> void by_ref_callee(F& f, A a) { f(a); }
template <class F> F copied(F f) { F g = f; return g; }
// The caller's object after a by-value closure call wrote to its parameter.
template <class F> long long after_write(F f, S24 s) { const S24& view = s; f(view); return s.a; }
inline void through_function(std::function<void(S8)> f, S8 s) { std::function<void(S8)> g = f; f(s); g(s); }
// A non-trivial result (sret) with an argument passed by pointer.
template <class F> int pointed_result(F f, S24 s) { return *f(s); }
template <class F> int text_result(F f, S24 s) { return static_cast<int>(f(s).size()); }
// The class arrives after the integer registers are used up, so it is read from the stack.
template <class F> void late_chars(F f) { f(1, 2, 3, 4, 5, 6, 7, 8, std::pair<char, char>(3, 4), 9); }
template <class F> void late_wide(F f) { f(1, 2, 3, 4, 5, 6, 7, 8, 9, Wide{3, 4}, 8); }
template <class F> void late_wide_floats(F f) { f(1, 2, 3, 4, 5, 6, 7, 8, 9, WideFloats{1.5f, 2.5f, 3.5f, 4.5f}, 8); }
}
