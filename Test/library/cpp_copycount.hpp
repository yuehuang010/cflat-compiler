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
inline int hhelper() { return 1; }
inline int hkk = 1;
inline H hobj{7};
inline void hreset() { hobj.v = 7; }
inline int hget() { return hobj.v; }
inline int hsl(H a, H& r = hobj) { r.v = 9; return a.v * 10000 + r.v; }
inline int hsc(H a, const H& r = hobj) { return a.v * 10000 + (&r == &hobj ? 1 : 0); }
inline int hadl(H a, H b = H(hhelper() + hkk)) { return a.v * 10000 + b.v; }
struct Holder { C c; };
// AGGELIDE: an element call or a constructor argument call is captured into the brace wrapper.
inline int inc(int x) { return x + 1; }
inline C mkfp(int (*f)(int)) { return C(f(1)); }
struct Outer { C c; int x; };
struct CHolder { explicit CHolder(C x) : c(static_cast<C&&>(x)) {} C c; };
struct CHHolder { CHolder ch; };
struct Thr { int v; Thr(int t) : v(t) { if (t) throw 1; } };
struct OuterT { C c; Thr t; };
struct CHOuterT { CHolder ch; Thr t; };
typedef int (*Cb)(int);
inline int guarded(Cb f, int x) { try { return f(x); } catch (int) { return -1; } }
// AGGELIDE2: a sole brace element call builds the constructor's by-value parameter in place.
struct NC { C c; NC(int x) : c(x) {} NC(const NC&) = delete; NC(NC&&) = delete; };
inline NC mknc(int x) { return NC(x); }
struct UNC { C c; UNC(NC n) : c(n.c.v) {} };
struct EXN { C c; explicit EXN(NC n) : c(n.c.v) {} };
struct M { C c; M(int x) : c(x) {} };
inline M mkm(int x) { return M(x); }
struct UNM { C c; UNM(M m) : c(m.c.v) {} };
struct FLD { int pad; C c; FLD(C x) : pad(0), c(static_cast<C&&>(x)) {} };
inline C mkfp2(int (*f)(int), int k) { return C(f(k)); }
// AGGELIDE3: a call into a deleted copy/move by-value parameter is made in the wrapper's argument.
inline int ncv(NC n) { return n.c.v; }
inline int ncv2(NC n, int k) { return n.c.v + k; }
inline int ncvk(int k, NC n) { return k * 10 + n.c.v; }
inline NC mkncT(int x, int t) { if (t) throw 1; return NC(x); }
inline int ncvT(NC n, int t) { if (t) throw 1; return n.c.v; }
inline NC mkncC(C c) { return NC(c.v + 10); }
inline NC mkncR(const C& c) { return NC(c.v + 20); }
inline int ncvv(NC a, NC b) { return a.c.v * 10 + b.c.v; }
inline NC mkncCk(C c, int k) { return NC(c.v + k); }
// AGGELIDE4: a captured call nested in a captured call (the inner one through its own free wrapper).
inline NC passnc(NC n) { St::note(5); return NC(n.c.v + 1); }
inline NC mkncN(int x) { St::note(7); return NC(x); }
inline NC mkncNT(int x, int t) { if (t) throw 1; St::note(7); return NC(x); }
// AGGELIDE4: two holders a brace builds in order; a noting class call (and a throwing one).
struct CH2 { CHolder a; CHolder b; };
inline C ntc(int x) { St::note(x); return C(x); }
inline C nttc(int x, int t) { if (t) throw 1; St::note(x); return C(x); }
// TERNELIDE: brace `?:` arms and sole factory calls built in the member (clang counts).
inline C mk7() { return C(7); }
inline C mk2(int x, int y) { return C(x * 10 + y); }
inline C& refc(C& c) { return c; }
inline const C& crefc(const C& c) { return c; }
struct Pair { C a; C b; };
struct Fac { static C make(int x) { return C(x); } C inst(int x) { return C(x + 1); } };
struct GC {
    int v;
    GC(C c) : v(c.v) { ++St::ctor; }
    GC(const GC& o) : v(o.v + 100) { ++St::copy; }
    GC(GC&& o) : v(o.v + 10) { ++St::move; }
};
struct HolGC { GC g; };
inline C mko(int x) { return C(x); }
inline Holder mko(long x) { return Holder{ C((int)x + 1) }; }
// TERNELIDE r2: an arm call reading a CFlat temporary's buffer; a static reference factory.
inline char tbuf[4] = {'A', 0, 0, 0};
inline C mkcs(const char* s) { return C(s[0]); }
struct FacR { static C make(int x) { return C(x); } static C& cr(C& c) { return c; } };
// `??` legs: copying v == 13 throws; `live` counts built objects, so a join must free only what it built.
struct ThrowCopy { int v; static inline int live = 0;
  ThrowCopy(int a) : v(a) { ++live; }
  ThrowCopy(const ThrowCopy& o) : v(o.v) { if (o.v == 13) throw 1; ++live; }
  ~ThrowCopy() { --live; }
  explicit operator bool() const { return v != 0; } };
inline ThrowCopy mkThrowCopy(int a) { return ThrowCopy(a); }
inline ThrowCopy mkThrowOr(int a, int t) { if (t) throw 1; return ThrowCopy(a); }
inline int throwCopyLive() { return ThrowCopy::live; }
}

namespace copycount2 {
inline int secret() { return 6; }
inline int cross_default(copycount::C a, copycount::C b = copycount::C(secret())) { return a.v * 10000 + b.v; }
inline int cross_two(copycount::C a, copycount::C b) { return a.v * 1000 + b.v; }
namespace in {
inline int kk = 2;
inline int nested_default(copycount::C a, copycount::C b = copycount::C(kk)) { return a.v * 10000 + b.v; }
inline int nested_two(copycount::C a, copycount::C b) { return a.v * 1000 + b.v; }
inline int nested_h_default(copycount::H a, copycount::H b = copycount::H(kk)) { return a.v * 10000 + b.v; }
inline int nested_h_two(copycount::H a, copycount::H b) { return a.v * 1000 + b.v; }
}
using copycount::C;
using copycount::H;
inline int using_default(C a, C b = C(secret())) { return a.v * 10000 + b.v; }
inline int using_two(C a, C b) { return a.v * 1000 + b.v; }
inline int using_h_default(H a, H b = H(secret())) { return a.v * 10000 + b.v; }
inline int using_h_two(H a, H b) { return a.v * 1000 + b.v; }
inline int cross_h_default(copycount::H a, copycount::H b = copycount::H(secret())) { return a.v * 10000 + b.v; }
inline int cross_h_two(copycount::H a, copycount::H b) { return a.v * 1000 + b.v; }
inline int cross_h_lref(copycount::H a, copycount::H& r = copycount::hobj) { r.v = 9; return a.v * 10000 + r.v; }
inline int cross_h_cref(copycount::H a, const copycount::H& r = copycount::hobj) { return a.v * 10000 + (&r == &copycount::hobj ? 1 : 0); }
inline int cross_h_cref_temp(copycount::H a, const copycount::H& b = copycount::H(8)) { return a.v * 10000 + b.v; }
inline int cross_h_rref_temp(copycount::H a, copycount::H&& b = copycount::H(9)) { return a.v * 10000 + b.v; }
}

namespace copycount_inline {
inline namespace v1 {
struct HI {
    int v;
    HI(int x) : v(x) { ++copycount::St::ctor; }
    HI(const HI& o) : v(o.v + 100) { ++copycount::St::copy; }
    HI(HI&& o) : v(o.v + 10) { ++copycount::St::move; }
};
inline HI hig{7};
}
inline int ti1(HI a, const HI& r = hig) { return a.v * 10000 + (&r == &hig ? 1 : 0); }
}

namespace copycount_template {
inline copycount::H hobj{7};
template <class T>
inline int u10(T a, const copycount::H& r = hobj) { return a.v * 10000 + (&r == &hobj ? 1 : 0); }
}
// COPYNS: reference-parameter defaults bound to globals (identity, write-through, member).
namespace copynsR4 {
struct H { int v; H(int x) : v(x) {} };
inline H hglobal{7};
inline int h_identity(int a, const H& r = hglobal)
{
    return a * 10000 + (&r == &hglobal ? 1 : 0);
}
struct C {
    int v;
    inline static int ctor = 0, copy = 0, move = 0, dtor = 0;
    C(int x) : v(x) { ++ctor; }
    C(const C& other) : v(other.v + 100) { ++copy; }
    C(C&& other) : v(other.v + 10) { ++move; }
    ~C() { ++dtor; }
    static void reset() { ctor = copy = move = dtor = 0; }
    static int sig() { return ctor * 1000 + copy * 100 + move * 10 + dtor; }
};
inline C cglobal{7};
struct Member
{
    int m3(int a, const C& r = cglobal) { return a * 10000 + (&r == &cglobal ? 1 : 0); }
};
}
namespace copynsR4Caller {
inline int c_write(copynsR4::C a, copynsR4::C& r = copynsR4::cglobal)
{
    r.v = 9;
    return a.v * 10000 + r.v;
}
}

namespace tdef {
using copycount::H;
template <class T> inline int t9(T a, const T& r = T(8)) { return a.v * 10000 + r.v; }
template <class T> inline int t9nd(T a, const H& r = H(8)) { return a.v * 10000 + r.v; }
template <class T> inline int t9v(T a, T r = T(8)) { return a.v * 10000 + r.v; }
template <class T> inline int t9rr(T a, T&& r = T(8)) { return a.v * 10000 + r.v; }
template <class T> inline int t9i(T a, int n) { return a.v * 10000 + n; }
struct M { template <class T> int m9(T a, const T& r = T(8)) { return a.v * 10000 + r.v; } };
struct Del { int v; Del(int x) : v(x) { ++copycount::St::ctor; }
    Del(const Del&) = delete; Del(Del&&) = delete; ~Del() { ++copycount::St::dtor; } };
struct OH { int v;
    OH(int x) : v(x) { ++copycount::St::ctor; copycount::St::note(1); }
    OH(const OH& o) : v(o.v + 100) { ++copycount::St::copy; copycount::St::note(3); }
    OH(OH&& o) : v(o.v + 10) { ++copycount::St::move; copycount::St::note(4); }
    ~OH() { ++copycount::St::dtor; }
};
inline int later() { return copycount::St::note(2); }
template <class T> inline int td(T a, int n) { return a.v * 10000 + n; }
struct Stable { int v; Stable(int x) : v(x) { ++copycount::St::ctor; }
    Stable(const Stable& o) : v(o.v) { ++copycount::St::copy; }
    Stable(Stable&& o) : v(o.v) { ++copycount::St::move; } };
struct SD : Stable { SD(int x) : Stable(x) {} };
struct BD { int v; BD(int n = 8) : v(n) { ++copycount::St::ctor; }
    BD(const BD& o) : v(o.v + 100) { ++copycount::St::copy; }
    BD(BD&& o) : v(o.v + 10) { ++copycount::St::move; } };
template <class T> inline int t9d(T a, const T& r = T{}) { return a.v * 10000 + r.v; }
template <class T> inline int t9c(T a, const Stable& r) { return a.v * 10000 + r.v; }
}
