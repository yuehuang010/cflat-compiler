#pragma once
#include <initializer_list>
namespace brlist {
struct V { int v; V(int x) : v(x) {} };
struct W { int w; W(const V& x) : w(x.v) {} };
struct E { int v; explicit E(int x) : v(x) {} };
struct L { int v; L(int x) : v(x) {} L(std::initializer_list<int>) : v(100) {} };
enum Color { Red, Green, Blue };
struct EN { int v; EN(Color color) : v((int)color) {} };
inline int e(std::initializer_list<E>) { return 1; }
inline int e(std::initializer_list<V>) { return 2; }
inline int e1(std::initializer_list<E>) { return 1; }
inline int e1(std::initializer_list<int*>) { return 2; }
inline int l(std::initializer_list<L> xs) { int n = 0; for (const L& x : xs) n += x.v; return n; }
inline int l(std::initializer_list<int*>) { return -1; }
inline int en(std::initializer_list<EN>) { return 1; }
inline int en(std::initializer_list<V>) { return 2; }
inline int sum(std::initializer_list<V> xs) { int n = 0; for (const V& x : xs) n += x.v; return n; }
inline int sum(std::initializer_list<W> xs) { int n = 0; for (const W& x : xs) n += x.w; return n; }
inline int sum(std::initializer_list<int> xs) { int n = 0; for (int x : xs) n += x; return n; }
inline int sum(std::initializer_list<long> xs) { int n = 0; for (long x : xs) n += (int)x; return n; }
struct S {
  int m(std::initializer_list<V> xs, int) { return 1000 + sum(xs); }
  int m(std::initializer_list<int> xs, int) { return 2000 + sum(xs); }
  int n(std::initializer_list<V> xs) { return 3000 + sum(xs); }
  int n(std::initializer_list<long> xs) { return 4000 + sum(xs); }
  int p(std::initializer_list<int*> xs, int) { return 5000 + (int)xs.size(); }
  int p(std::initializer_list<V> xs, int) { return 6000 + sum(xs); }
  int r(std::initializer_list<W> xs, int) { return 7000 + sum(xs); }
  int r(std::initializer_list<V> xs, int) { return 8000 + sum(xs); }
  template<class T> int t(std::initializer_list<T> xs, int) { return 9000 + (int)xs.size(); }
  int t(std::initializer_list<V> xs, int) { return 10000 + sum(xs); }
  template<class T> int w(std::initializer_list<T>, int) { static_assert(sizeof(T) == 0, "boom"); return 0; }
  int w(std::initializer_list<V>, int) { return 10000; }
  int e1(std::initializer_list<E>) { return 1; }
  int e1(std::initializer_list<int*>) { return 2; }
};
inline int fm(std::initializer_list<V> xs, int) { return 1000 + sum(xs); }
inline int fm(std::initializer_list<int> xs, int) { return 2000 + sum(xs); }
inline int fn(std::initializer_list<V> xs) { return 3000 + sum(xs); }
inline int fn(std::initializer_list<long> xs) { return 4000 + sum(xs); }
inline int fp(std::initializer_list<int*> xs, int) { return 5000 + (int)xs.size(); }
inline int fp(std::initializer_list<V> xs, int) { return 6000 + sum(xs); }
inline int fr(std::initializer_list<W> xs, int) { return 7000 + sum(xs); }
inline int fr(std::initializer_list<V> xs, int) { return 8000 + sum(xs); }
// ILNEW: `new K{...}` is list-initialization, as `K k{...}` is; the list wins over an int ctor.
struct NilShort { int k; NilShort(std::initializer_list<short> l) : k(100 + (int)l.size()) {} NilShort(int x) : k(x) {} };
struct NilOnly { int k; NilOnly(std::initializer_list<int> l) : k(200 + (int)l.size()) {} };
struct NilCopy { int k; NilCopy(int x) : k(x) {} NilCopy(const NilCopy& o) : k(o.k + 100) {} };
struct NilCnt { int k; NilCnt(std::initializer_list<short> l) : k(100 + (int)l.size()) {} NilCnt(int x) : k(x) {} NilCnt(const NilCnt& o) : k(o.k + 50) {} };
inline NilCnt mkNilCnt() { return NilCnt(9); }
struct NilTpl { int k; template<class T> NilTpl(std::initializer_list<T> l) : k(200 + (int)l.size()) {} NilTpl(int x) : k(x) {} };
// ILNEW r3: a deleted or private init-list ctor is refused by `new K{...}`, as by a declaration.
struct NilDelT { int k; template<class T> NilDelT(std::initializer_list<T>) = delete; NilDelT(int x) : k(x) {} };
struct NilDelN { int k; NilDelN(std::initializer_list<int>) = delete; NilDelN(int x) : k(x) {} };
class NilPriv { template<class T> NilPriv(std::initializer_list<T>) : k(100) {} public: int k; NilPriv(int x) : k(x) {} };
struct NilHas { NilCnt get() const { return NilCnt(9); } };
// NESTNEW: a nested brace element is one element (aggregate member, class parameter, list element).
struct NnP2 { int a; int b; };
struct NnAgg2 { NnP2 p; NnP2 q; };
struct NnWrap { int k; NnWrap(NnP2 p) : k(p.a * 10 + p.b) {} };
// NEWDER: a derived prvalue passed to a base-class constructor binds K(K&&) (clang: move).
struct NilBase { int k; NilBase(int x) : k(x) {} NilBase(const NilBase& o) : k(o.k + 50) {} NilBase(NilBase&& o) : k(o.k + 1000) {} };
struct NilDer : NilBase { NilDer(int x) : NilBase(x) {} };
inline NilDer mkNilDer() { return NilDer(9); }
// NILSELF: an initializer_list<T> ctor taking the class itself wins over elision ([over.match.list]).
struct NilSelf { int k; NilSelf(std::initializer_list<NilSelf> l) : k(300 + (int)l.size()) {} NilSelf(int x) : k(x) {} NilSelf(const NilSelf& o) : k(o.k + 50) {} NilSelf(NilSelf&& o) : k(o.k) {} };
inline NilSelf mkNilSelf() { return NilSelf(9); }
// LKINIT: an init_list<K> ctor with a required extra parameter is not an initializer-list ctor (clang: 9).
struct LkN { int k; LkN(std::initializer_list<LkN> l, int e) : k(300 + (int)l.size() + e) {} LkN(int x) : k(x) {} LkN(const LkN& o) : k(o.k + 50) {} LkN(LkN&& o) : k(o.k + 2000) {} };
inline LkN mkLkN() { return LkN(9); }
// LKINIT: the element converts from the class by operator W (clang: 301).
struct LkW { int k; };
struct LkC { int k; LkC(std::initializer_list<LkW> l) : k(300 + (int)l.size()) {} LkC(int x) : k(x) {} LkC(const LkC& o) : k(o.k + 50) {} LkC(LkC&& o) : k(o.k) {} operator LkW() const { return LkW{5}; } };
inline LkC mkLkC() { return LkC(9); }
// LKINIT: a const& initializer_list<K> parameter is an initializer-list constructor (clang: 301).
struct LkR { int k; LkR(const std::initializer_list<LkR>& l) : k(300 + (int)l.size()) {} LkR(int x) : k(x) {} LkR(const LkR& o) : k(o.k + 50) {} LkR(LkR&& o) : k(o.k) {} };
inline LkR mkLkR() { return LkR(9); }
// LKREF 1: operator W& / const W& / W&& as the class -> E conversion (clang: 301).
struct LrW { int k; };
struct LrRef { int k; LrRef(std::initializer_list<LrW> l) : k(300 + (int)l.size()) {} LrRef(int x) : k(x) {} LrRef(const LrRef& o) : k(o.k + 50) {} LrRef(LrRef&& o) : k(o.k) {} operator LrW&() { static LrW w{5}; return w; } };
struct LrCRef { int k; LrCRef(std::initializer_list<LrW> l) : k(300 + (int)l.size()) {} LrCRef(int x) : k(x) {} LrCRef(const LrCRef& o) : k(o.k + 50) {} LrCRef(LrCRef&& o) : k(o.k) {} operator const LrW&() const { static LrW w{5}; return w; } };
struct LrRRef { int k; LrRRef(std::initializer_list<LrW> l) : k(300 + (int)l.size()) {} LrRRef(int x) : k(x) {} LrRRef(const LrRRef& o) : k(o.k + 50) {} LrRRef(LrRRef&& o) : k(o.k) {} operator LrW&&() { static LrW w{5}; return static_cast<LrW&&>(w); } };
inline LrRef mkLrRef() { return LrRef(9); }
inline LrCRef mkLrCRef() { return LrCRef(9); }
inline LrRRef mkLrRRef() { return LrRRef(9); }
// LKREF 2: operator WD() with WD : W converts to E = W (clang: 301).
struct LrBase { int k; };
struct LrDer : LrBase {};
struct LrD { int k; LrD(std::initializer_list<LrBase> l) : k(300 + (int)l.size()) {} LrD(int x) : k(x) {} LrD(const LrD& o) : k(o.k + 50) {} LrD(LrD&& o) : k(o.k) {} operator LrDer() const { return LrDer{}; } };
inline LrD mkLrD() { return LrD(9); }
// LKREF 3: const element spelling in the initializer_list parameter (clang: 301).
struct LrCK1 { int k; LrCK1(std::initializer_list<const LrCK1> l) : k(300 + (int)l.size()) {} LrCK1(int x) : k(x) {} LrCK1(const LrCK1& o) : k(o.k + 50) {} LrCK1(LrCK1&& o) : k(o.k) {} };
struct LrCK2 { int k; LrCK2(const std::initializer_list<const LrCK2>& l) : k(300 + (int)l.size()) {} LrCK2(int x) : k(x) {} LrCK2(const LrCK2& o) : k(o.k + 50) {} LrCK2(LrCK2&& o) : k(o.k) {} };
inline LrCK1 mkLrCK1() { return LrCK1(9); }
inline LrCK2 mkLrCK2() { return LrCK2(9); }
// LKREF 4: the class derives from the element (clang: 301).
struct LrEB { int k; };
struct LrKB : LrEB { int own; LrKB(std::initializer_list<LrEB> l) : own(300 + (int)l.size()) {} LrKB(int x) : own(x) {} LrKB(const LrKB& o) : own(o.own + 50) {} LrKB(LrKB&& o) : own(o.own) {} };
inline LrKB mkLrKB() { return LrKB(9); }
// LKREF r2: `const E` elements of another class: a const& list of const W with a const W& operator (clang: 301).
struct LrCW { int k; };
struct LrCRefT { int k; LrCRefT(const std::initializer_list<const LrCW>& l) : k(300 + (int)l.size()) {} LrCRefT(int x) : k(x) {} LrCRefT(const LrCRefT& o) : k(o.k + 50) {} LrCRefT(LrCRefT&& o) : k(o.k) {} operator const LrCW&() const { static LrCW w{5}; return w; } };
inline LrCRefT mkLrCRefT() { return LrCRefT(9); }
// LKREF r2: `const E` element of a base class, with the class deriving from it (clang: 301).
struct LrCB { int k; };
struct LrCBT : LrCB { int own; LrCBT(std::initializer_list<const LrCB> l) : own(300 + (int)l.size()) {} LrCBT(int x) : own(x) {} LrCBT(const LrCBT& o) : own(o.own + 50) {} LrCBT(LrCBT&& o) : own(o.own) {} };
inline LrCBT mkLrCBT() { return LrCBT(9); }
// LKREF r2: `const E` element of another class, the class converts by value (clang: 301).
struct LrCV { int k; };
struct LrCVT { int k; LrCVT(std::initializer_list<const LrCV> l) : k(300 + (int)l.size()) {} LrCVT(int x) : k(x) {} LrCVT(const LrCVT& o) : k(o.k + 50) {} LrCVT(LrCVT&& o) : k(o.k) {} operator LrCV() const { return LrCV{5}; } };
inline LrCVT mkLrCVT() { return LrCVT(9); }
// LKREF r3: a `const` scalar element, the class converts to it (clang: 301).
struct LrCIT { int k; LrCIT(std::initializer_list<const int> l) : k(300 + (int)l.size()) {} LrCIT(int x) : k(x) {} LrCIT(const LrCIT& o) : k(o.k + 50) {} LrCIT(LrCIT&& o) : k(o.k) {} operator int() const { return 5; } };
inline LrCIT mkLrCIT() { return LrCIT(9); }
}
