// C++ class types for the file-scope dynamic-initializer legs of test_cpp_interop.cb (GLOBCXX).
// Values were checked against clang++ -std=c++20 (ctor, copy and element counts included).
#pragma once
#include <array>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace globcxx {
struct Foo { int value = 3; };
struct R { int value; R(const Foo* p) : value(p ? p->value : 0) {} };
struct I { int value; I(int i) : value(i) {} };
struct PP { int value; PP(const Foo* const* p) : value(p ? 9 : 0) {} };
struct Self { Self* me; int value; Self(const Foo* p) : me(this), value(p->value) {} };
struct Pair { int a; int b; Pair(int x, int y) : a(x), b(y) {} };
struct Cnt { int copies; Cnt(const Foo* p) : copies(p ? 0 : -1) {} Cnt(const Cnt& o) : copies(o.copies + 1) {} };
inline Cnt mkc(const Foo* p) { return Cnt(p); }
inline std::vector<int> mkv() { return std::vector<int>(3, 7); }
inline std::unique_ptr<int> mkup() { return std::make_unique<int>(7); }
inline std::shared_ptr<int> mksp() { return std::make_shared<int>(8); }
}

// r2: reference members behind templates, bases and C arrays the file has not instantiated yet.
namespace globcxx2 {
struct RH2 { const int& r; int z; };
struct W2 { std::array<RH2, 1> a; };
struct Nest2 { W2 inner; int tag; };
struct RBase2 { const int& r; };
struct DRB2 : RBase2 { int k; };
struct CArr2 { RH2 items[1]; };
struct IL2 { std::initializer_list<int> il; };
struct IL2n { IL2 inner; int k; };
struct Pt2 { int x; int y; };
struct Tagged2 { int a; int b; int sum() const { return a + b; } };
}

// r3: reference members behind fields whose class nothing else in the file requests. The `m` twins
// are named by the test file, so the two answers can be compared.
namespace globcxx3 {
struct RH { const int& r; int z; };
struct RHm { const int& r; int z; };
struct A { int x; int y; };
template<class T> struct TR { const T& r; int k; };
template<class T> struct Box { T a; };
template<class T, class P> struct TPtr { T v; P p; };
template<class P> struct RTmp { const int& r; P p; };
struct W2 { std::array<RH, 1> a; };
struct W2m { std::array<RHm, 1> a; };
struct RBox { Box<RH> b; };
struct RBoxA { Box<RH> b[2]; };
struct TRH { TR<int> t; };
struct RTmpl { TR<int> t[1]; };
struct Nest { std::array<std::array<RH, 1>, 1> a; };
struct RCq { const std::array<RH, 1> a; };
using Al = std::array<RH, 1>;
struct RAl { Al a; };
struct RPt { TPtr<RH, const char*> t; };
struct RPp { TPtr<RH, int*> t; };
struct RQ { std::array<RTmp<int*>, 1> a; };
struct W2k { int q; std::array<RH, 2> a; int z; };
struct WBase : W2 { int k; };
struct WArr { W2 w[2]; };
struct WStr { std::array<RH, 1> a; std::string s; std::vector<int> v; std::optional<int> o; };
struct RSe { std::array<A, 2> a; const int& r; };
struct RSg { A a[2]; const int& r; };
struct RSh { int a[3]; const int& r; };
struct RSk { A a[2]; int m[2][2]; const int& r; int z; };
struct RSf { std::array<A, 2> a; std::array<RH, 1> h; };
struct RSj { std::array<A, 2> a; std::optional<int> o; std::string s; std::vector<int> v; const int& r; };
struct IlPtr { TPtr<std::initializer_list<int>, const char*> t; };
inline int nx() { static int n = 5; return ++n; }
inline A mka(int x) { return A{x, x + 1}; }
inline void churn() { volatile int a[512]; for (int i = 0; i < 512; ++i) a[i] = 0x7777; }
inline int rdRPt(const RPt& g) { return g.t.v.r; }
inline int rdRPp(const RPp& g) { return g.t.v.r; }
inline int rdRQ(const RQ& g) { return g.a[0].r; }
struct RPi { int* const& r; int k; };
struct WPi { std::array<RPi, 1> a; };
struct RPv { void* const& r; int k; };
struct RLL { const long long& r; int k; };
struct RIm { int& r; int k; };
enum E3 { e3a, e3b, e3c };
struct REn { const E3& r; int k; };
struct RSr { const std::string& s; int k; };
struct RB { const A& r; int k; };
struct RAr { const int (&a)[2]; int k; };
struct Pad { int p; };
struct PB { int v; };
struct PD : Pad, PB {};
struct RPb { PB* const& r; int k; };
struct RDm { const int& r = 5; int k = 1; };
// Defaults that name a program-lifetime object: a global brace may omit them.
inline int dgSrc = 3;
inline A dgA{4, 5};
inline const int& dgRef() { return dgSrc; }
struct DG { int k = 1; const int& r = dgSrc; };
struct DO { int k = 1; const A& a = dgA; };
struct DF { int k = 1; const int& r = dgRef(); };
struct DN { DG d; int z = 2; };
inline void dgSet(int v) { dgSrc = v; dgA.x = v; }
inline int rdPi(const RPi& x) { return *x.r; }
inline int rdWPi(const WPi& x) { return *x.a[0].r; }
inline int rdPv(const RPv& x) { return *static_cast<int*>(x.r); }
inline int rdLL(const RLL& x) { return static_cast<int>(x.r); }
inline int rdIm(const RIm& x) { return x.r; }
inline int rdEn(const REn& x) { return static_cast<int>(x.r); }
inline int rdSr(const RSr& x) { return static_cast<int>(x.s.size()); }
}
