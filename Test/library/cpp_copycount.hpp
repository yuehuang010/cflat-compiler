// COPYCOUNT: C++ by-value arguments and aggregate members built in place, counted against clang++ -std=c++20.
// St::sig() = ctor*1000 + copy*100 + move*10 + dtor; a copy adds 100 and a move adds 10 to the value.
#pragma once
namespace copycount {
struct St {
    inline static int ctor = 0, copy = 0, move = 0, dtor = 0, order = 0;
    static void reset() { ctor = copy = move = dtor = order = 0; }
    static int sig() { return ctor * 1000 + copy * 100 + move * 10 + dtor; }
    static int note(int d) { order = order * 10 + d; return d; }
};
struct C {
    int v;
    C() : v(0) { ++St::ctor; }
    C(int x) : v(x) { ++St::ctor; }
    C(const C& o) : v(o.v + 100) { ++St::copy; }
    C(C&& o) : v(o.v + 10) { ++St::move; }
    ~C() { ++St::dtor; }
};
inline C mk(int x) { return C(x); }
inline const C mkc(int x) { return C(x); }
inline int bump(int* x) { return ++*x; }
// A non-template member beside a member template: clang prefers the non-template on a tie.
struct Host {
    int mix(C a) { return 10 + a.v; }
    template <class T> int mix(T a) { return 20 + a.v; }
};
struct Host2 {
    int k = 1;
    int mc(C a) const { return 50 + a.v + k; }
    template <class T> int mc(T a) const { return 60 + a.v; }
    int m2(C a, int b) { return 70 + a.v * 10 + b; }
    template <class T> int m2(T a, long b) { return 80 + a.v; }
};
struct HostD : Host { int pad = 0; };
// A non-final pack is a non-deduced context: a constructor deduces it empty.
struct PackLead {
    int v;
    template <class... A> PackLead(A&... rest, int a, int b) : v(1000 + a * 100 + b * 10 + (int)sizeof...(A)) {}
};
struct PackD { int v; template <class... A> PackD(A&... rest, int a, int b, int c = 3) : v(3000 + a * 100 + b * 10 + c) {} };
// No destructor: calls taking H by value bind through the clang wrapper.
struct H { int v; H(int x) : v(x) { ++St::ctor; } H(const H& o) : v(o.v + 100) { ++St::copy; } H(H&& o) : v(o.v + 10) { ++St::move; } };
inline H hmk(int x) { St::note(x); return H(x); }
inline int hdef(H a, H b = H(1)) { return a.v * 10000 + b.v; }
inline int hone(H a) { return a.v; }
inline int hmix2(H a, H b) { return a.v * 1000 + b.v; }
inline int hord(H a, int b = St::note(5)) { return a.v * 10 + b; }
inline int hdef3(H a, int k = 2, H b = H(1)) { return a.v * 10000 + k * 1000 + b.v; }
struct Holder { C c; };
}
