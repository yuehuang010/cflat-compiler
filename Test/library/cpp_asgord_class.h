#pragma once
// Assignment order on a C++ class destination: every call appends one digit, clang++ -std=c++20 is the oracle.
namespace asgcxx {
inline int trace = 0, live = 0, copies = 0;
inline int note(int digit, int value) { trace = trace * 10 + digit; return value; }
inline void reset() { trace = 0; copies = 0; }
struct C {
    int v; int* p;
    C() : v(0), p(new int(0)) { ++live; }
    C(int x) : v(x), p(new int(x)) { ++live; note(6, 0); }
    C(const C& o) : v(o.v), p(new int(*o.p)) { ++live; ++copies; }
    C(C&& o) noexcept : v(o.v), p(o.p) { o.p = nullptr; o.v = -1; ++live; }
    C& operator=(const C& o) { note(7, 0); ++copies; *p = *o.p; v = o.v; return *this; }
    C& operator=(C&& o) { note(8, 0); int* old = p; p = o.p; o.p = old; v = o.v; o.v = -1; return *this; }
    C& operator+=(const C& o) { note(9, 0); v += o.v; *p += *o.p; return *this; }
    C& operator+=(int x) { note(9, 0); v += x; *p += x; return *this; }
    ~C() { --live; delete p; }
    int get() const { return *p; }
};
struct Quad { int a; int b; };
struct Field { C c; int n = 0; };
struct From { int v; operator C() const { return C(v); } };
inline C make(int digit, int x) { note(digit, 0); C c; c.v = x; *c.p = x; return c; }
inline C makeNoexcept(int digit, int x) noexcept { return make(digit, x); }
inline C bump(int* i) { ++*i; return make(2, 5); }
inline C& ref(C* c, int digit) { note(digit, 0); return *c; }
inline C* ptr(C* c, int digit) { note(digit, 0); return c; }
inline Field field(int digit) { note(digit, 0); return Field(); }
inline Quad quad(int digit, int x) { note(digit, 0); return Quad{x, x}; }
inline From from(int digit, int x) { note(digit, 0); return From{x}; }
inline int raise(int digit) { note(digit, 0); throw 4; }
inline C raiseClass(int digit) { note(digit, 0); throw 5; }
}
