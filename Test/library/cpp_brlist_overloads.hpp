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
// LKTPL 1: a template-id element, value and reference conversion (clang: 301).
template<class X> struct LpBox { X v; };
struct LpTL { int k; LpTL(std::initializer_list<LpBox<int>> l) : k(300 + (int)l.size()) {} LpTL(int x) : k(x) {} LpTL(const LpTL& o) : k(o.k + 50) {} LpTL(LpTL&& o) : k(o.k) {} operator LpBox<int>() const { return LpBox<int>{5}; } };
struct LpTR { int k; LpTR(std::initializer_list<LpBox<int>> l) : k(300 + (int)l.size()) {} LpTR(int x) : k(x) {} LpTR(const LpTR& o) : k(o.k + 50) {} LpTR(LpTR&& o) : k(o.k) {} operator LpBox<int>&() { static LpBox<int> b{5}; return b; } };
inline LpTL mkLpTL() { return LpTL(9); }
inline LpTR mkLpTR() { return LpTR(9); }
// LKTPL 2: a pointer element via operator W* / W*&, a const W* element, a derived pointer (clang: 301).
struct LpPW { int k; };
struct LpPDer : LpPW { };
struct LpPT { int k; LpPT(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpPT(int x) : k(x) {} LpPT(const LpPT& o) : k(o.k + 50) {} LpPT(LpPT&& o) : k(o.k) {} operator LpPW*() const { return nullptr; } };
struct LpPR { int k; LpPR(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpPR(int x) : k(x) {} LpPR(const LpPR& o) : k(o.k + 50) {} LpPR(LpPR&& o) : k(o.k) {} operator LpPW*&() { static LpPW* p = nullptr; return p; } };
struct LpPC { int k; LpPC(std::initializer_list<const LpPW*> l) : k(300 + (int)l.size()) {} LpPC(int x) : k(x) {} LpPC(const LpPC& o) : k(o.k + 50) {} LpPC(LpPC&& o) : k(o.k) {} operator LpPW*() const { return nullptr; } };
struct LpPD { int k; LpPD(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpPD(int x) : k(x) {} LpPD(const LpPD& o) : k(o.k + 50) {} LpPD(LpPD&& o) : k(o.k) {} operator LpPDer*() const { return nullptr; } };
inline LpPT mkLpPT() { return LpPT(9); }
inline LpPR mkLpPR() { return LpPR(9); }
inline LpPC mkLpPC() { return LpPC(9); }
inline LpPD mkLpPD() { return LpPD(9); }
// LKTPL negatives: const pointee into a non-const element, unrelated pointer, explicit, other template (clang: 9).
struct LpNC { int k; LpNC(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpNC(int x) : k(x) {} LpNC(const LpNC& o) : k(o.k + 50) {} LpNC(LpNC&& o) : k(o.k) {} operator const LpPW*() const { return nullptr; } };
struct LpNI { int k; LpNI(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpNI(int x) : k(x) {} LpNI(const LpNI& o) : k(o.k + 50) {} LpNI(LpNI&& o) : k(o.k) {} operator int*() const { return nullptr; } };
struct LpNE { int k; LpNE(std::initializer_list<LpPW*> l) : k(300 + (int)l.size()) {} LpNE(int x) : k(x) {} LpNE(const LpNE& o) : k(o.k + 50) {} LpNE(LpNE&& o) : k(o.k) {} explicit operator LpPW*() const { return nullptr; } };
struct LpNT { int k; LpNT(std::initializer_list<LpBox<int>> l) : k(300 + (int)l.size()) {} LpNT(int x) : k(x) {} LpNT(const LpNT& o) : k(o.k + 50) {} LpNT(LpNT&& o) : k(o.k) {} operator LpBox<long>() const { return LpBox<long>{5}; } };
inline LpNC mkLpNC() { return LpNC(9); }
inline LpNI mkLpNI() { return LpNI(9); }
inline LpNE mkLpNE() { return LpNE(9); }
inline LpNT mkLpNT() { return LpNT(9); }
// LKTPL r2: a template-id element with a `*` inside its argument, and void pointer elements (clang: 301; negative 9).
struct LpIR { int k; LpIR(std::initializer_list<LpBox<int*>> l) : k(300 + (int)l.size()) {} LpIR(int x) : k(x) {} LpIR(const LpIR& o) : k(o.k + 50) {} LpIR(LpIR&& o) : k(o.k) {} operator LpBox<int*>&() { static LpBox<int*> b{nullptr}; return b; } };
struct LpVP { int k; LpVP(std::initializer_list<void*> l) : k(300 + (int)l.size()) {} LpVP(int x) : k(x) {} LpVP(const LpVP& o) : k(o.k + 50) {} LpVP(LpVP&& o) : k(o.k) {} operator LpPW*() const { return nullptr; } };
struct LpVC { int k; LpVC(std::initializer_list<const void*> l) : k(300 + (int)l.size()) {} LpVC(int x) : k(x) {} LpVC(const LpVC& o) : k(o.k + 50) {} LpVC(LpVC&& o) : k(o.k) {} operator LpPW*() const { return nullptr; } };
struct LpVN { int k; LpVN(std::initializer_list<void*> l) : k(300 + (int)l.size()) {} LpVN(int x) : k(x) {} LpVN(const LpVN& o) : k(o.k + 50) {} LpVN(LpVN&& o) : k(o.k) {} operator const LpPW*() const { return nullptr; } };
// LKTPL r3: a const pointer element from a const pointer operator (clang: 301).
struct LpCC { int k; LpCC(std::initializer_list<const void*> l) : k(300 + (int)l.size()) {} LpCC(int x) : k(x) {} LpCC(const LpCC& o) : k(o.k + 50) {} LpCC(LpCC&& o) : k(o.k) {} operator const LpPW*() const { return nullptr; } };
struct LpCW { int k; LpCW(std::initializer_list<const LpPW*> l) : k(300 + (int)l.size()) {} LpCW(int x) : k(x) {} LpCW(const LpCW& o) : k(o.k + 50) {} LpCW(LpCW&& o) : k(o.k) {} operator const LpPW*() const { return nullptr; } };
inline LpCC mkLpCC() { return LpCC(9); }
inline LpCW mkLpCW() { return LpCW(9); }
inline LpIR mkLpIR() { return LpIR(9); }
inline LpVP mkLpVP() { return LpVP(9); }
inline LpVC mkLpVC() { return LpVC(9); }
inline LpVN mkLpVN() { return LpVN(9); }
// LKFPTR 1: a function-pointer element from an operator returning the same type through a typedef (clang: 301).
struct LfW { int w; };
struct LfDPriv : private LfW {};
struct LfDProt : protected LfW {};
using LfFP = int (*)(int);
inline int lfOne(int x) { return x; }
struct LkfFPT { int k; LkfFPT(std::initializer_list<int (*)(int)> l) : k(300 + (int)l.size()) {} LkfFPT(int x) : k(x) {} LkfFPT(const LkfFPT& o) : k(o.k + 50) {} LkfFPT(LkfFPT&& o) : k(o.k) {} operator LfFP() const { return &lfOne; } };
inline LkfFPT mkLkfFPT() { return LkfFPT(9); }
// LKFPTR 1: a `W **` element from `operator W **`, a `void *` element from one, a `Box<int *> **` element (clang: 301).
struct LkfPPT { int k; LkfPPT(std::initializer_list<LfW**> l) : k(300 + (int)l.size()) {} LkfPPT(int x) : k(x) {} LkfPPT(const LkfPPT& o) : k(o.k + 50) {} LkfPPT(LkfPPT&& o) : k(o.k) {} operator LfW**() const { static LfW* p = nullptr; static LfW** pp = &p; return pp; } };
inline LkfPPT mkLkfPPT() { return LkfPPT(9); }
struct LkfVPT { int k; LkfVPT(std::initializer_list<void*> l) : k(300 + (int)l.size()) {} LkfVPT(int x) : k(x) {} LkfVPT(const LkfVPT& o) : k(o.k + 50) {} LkfVPT(LkfVPT&& o) : k(o.k) {} operator LfW**() const { static LfW* p = nullptr; static LfW** pp = &p; return pp; } };
inline LkfVPT mkLkfVPT() { return LkfVPT(9); }
struct LkfBPT { int k; LkfBPT(std::initializer_list<LpBox<int*>**> l) : k(300 + (int)l.size()) {} LkfBPT(int x) : k(x) {} LkfBPT(const LkfBPT& o) : k(o.k + 50) {} LkfBPT(LkfBPT&& o) : k(o.k) {} operator LpBox<int*>**() const { static LpBox<int*>* p = nullptr; static LpBox<int*>** pp = &p; return pp; } };
inline LkfBPT mkLkfBPT() { return LkfBPT(9); }
// LKFPTR 2: a derived pointer through a private or protected base is refused by brace init (clang: error).
struct LkfRPriv { int k; LkfRPriv(std::initializer_list<LfW*> l) : k(300 + (int)l.size()) {} LkfRPriv(int x) : k(x) {} LkfRPriv(const LkfRPriv& o) : k(o.k + 50) {} LkfRPriv(LkfRPriv&& o) : k(o.k) {} operator LfDPriv*() const { return nullptr; } };
struct LkfRProt { int k; LkfRProt(std::initializer_list<LfW*> l) : k(300 + (int)l.size()) {} LkfRProt(int x) : k(x) {} LkfRProt(const LkfRProt& o) : k(o.k + 50) {} LkfRProt(LkfRProt&& o) : k(o.k) {} operator LfDProt*() const { return nullptr; } };
inline LkfRPriv mkLkfRPriv() { return LkfRPriv(9); }
inline LkfRProt mkLkfRProt() { return LkfRProt(9); }
// LKQUAL 1: [conv.qual] on multi-level pointers: const added at a level needs const at every level between it and
// the outermost pointer (clang: 301, 301, 301, 301; `const W **` from `W **` stays 9).
struct LqW { int w; };
struct LqCC { int k; LqCC(std::initializer_list<const LqW* const*> l) : k(300 + (int)l.size()) {} LqCC(int x) : k(x) {} LqCC(const LqCC& o) : k(o.k + 50) {} LqCC(LqCC&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
struct LqMC { int k; LqMC(std::initializer_list<LqW* const*> l) : k(300 + (int)l.size()) {} LqMC(int x) : k(x) {} LqMC(const LqMC& o) : k(o.k + 50) {} LqMC(LqMC&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
struct LqCP { int k; LqCP(std::initializer_list<const LqW**> l) : k(300 + (int)l.size()) {} LqCP(int x) : k(x) {} LqCP(const LqCP& o) : k(o.k + 50) {} LqCP(LqCP&& o) : k(o.k) {} operator const LqW**() const { static const LqW* p = nullptr; static const LqW** pp = &p; return pp; } };
struct LqCI { int k; LqCI(std::initializer_list<const LqW* const*> l) : k(300 + (int)l.size()) {} LqCI(int x) : k(x) {} LqCI(const LqCI& o) : k(o.k + 50) {} LqCI(LqCI&& o) : k(o.k) {} operator const LqW* const*() const { static const LqW* p = nullptr; static const LqW* const* pp = &p; return pp; } };
struct LqNW { int k; LqNW(std::initializer_list<const LqW**> l) : k(300 + (int)l.size()) {} LqNW(int x) : k(x) {} LqNW(const LqNW& o) : k(o.k + 50) {} LqNW(LqNW&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
struct LqNM { int k; LqNM(std::initializer_list<LqW* const*> l) : k(300 + (int)l.size()) {} LqNM(int x) : k(x) {} LqNM(const LqNM& o) : k(o.k + 50) {} LqNM(LqNM&& o) : k(o.k) {} operator const LqW* const*() const { static const LqW* p = nullptr; static const LqW* const* pp = &p; return pp; } };
inline LqCC mkLqCC() { return LqCC(9); }
inline LqMC mkLqMC() { return LqMC(9); }
inline LqCP mkLqCP() { return LqCP(9); }
inline LqCI mkLqCI() { return LqCI(9); }
inline LqNW mkLqNW() { return LqNW(9); }
inline LqNM mkLqNM() { return LqNM(9); }
// LKQUAL 2: `const void *` takes `const W **` (clang: 301); `void *` takes it too, its pointee being unqualified (301);
// `void *` from a const pointee is refused (9).
struct LqVC { int k; LqVC(std::initializer_list<const void*> l) : k(300 + (int)l.size()) {} LqVC(int x) : k(x) {} LqVC(const LqVC& o) : k(o.k + 50) {} LqVC(LqVC&& o) : k(o.k) {} operator const LqW**() const { static const LqW* p = nullptr; static const LqW** pp = &p; return pp; } };
struct LqVV { int k; LqVV(std::initializer_list<void*> l) : k(300 + (int)l.size()) {} LqVV(int x) : k(x) {} LqVV(const LqVV& o) : k(o.k + 50) {} LqVV(LqVV&& o) : k(o.k) {} operator const LqW**() const { static const LqW* p = nullptr; static const LqW** pp = &p; return pp; } };
struct LqVN { int k; LqVN(std::initializer_list<void*> l) : k(300 + (int)l.size()) {} LqVN(int x) : k(x) {} LqVN(const LqVN& o) : k(o.k + 50) {} LqVN(LqVN&& o) : k(o.k) {} operator const LqW*() const { static const LqW w{0}; return &w; } };
inline LqVC mkLqVC() { return LqVC(9); }
inline LqVV mkLqVV() { return LqVV(9); }
inline LqVN mkLqVN() { return LqVN(9); }
// LKQUAL 3: noexcept function pointers ([conv.fctptr]): noexcept -> plain and noexcept -> noexcept take it, plain -> noexcept
// is refused (clang: 301, 301, 9).
inline int lqOneN(int x) noexcept { return x; }
inline int lqOneP(int x) { return x; }
using LqFNP = int (*)(int) noexcept;
using LqFPl = int (*)(int);
struct LqFN { int k; LqFN(std::initializer_list<int (*)(int)> l) : k(300 + (int)l.size()) {} LqFN(int x) : k(x) {} LqFN(const LqFN& o) : k(o.k + 50) {} LqFN(LqFN&& o) : k(o.k) {} operator LqFNP() const { return &lqOneN; } };
struct LqFE { int k; LqFE(std::initializer_list<LqFNP> l) : k(300 + (int)l.size()) {} LqFE(int x) : k(x) {} LqFE(const LqFE& o) : k(o.k + 50) {} LqFE(LqFE&& o) : k(o.k) {} operator LqFNP() const { return &lqOneN; } };
struct LqFP { int k; LqFP(std::initializer_list<LqFNP> l) : k(300 + (int)l.size()) {} LqFP(int x) : k(x) {} LqFP(const LqFP& o) : k(o.k + 50) {} LqFP(LqFP&& o) : k(o.k) {} operator LqFPl() const { return &lqOneP; } };
inline LqFN mkLqFN() { return LqFN(9); }
inline LqFE mkLqFE() { return LqFE(9); }
inline LqFP mkLqFP() { return LqFP(9); }
// volatile as a whole word per pointer level (not inside a class name / template argument).
struct volatileLqW { int w; };
template <class T> struct LqBox { T t; };
struct LqVo { int k; LqVo(std::initializer_list<volatile LqW*> l) : k(300 + (int)l.size()) {} LqVo(int x) : k(x) {} LqVo(const LqVo& o) : k(o.k + 50) {} LqVo(LqVo&& o) : k(o.k) {} operator LqW*() const { return nullptr; } };
inline LqVo mkLqVo() { return LqVo(9); }
struct LqVn { int k; LqVn(std::initializer_list<volatileLqW*> l) : k(300 + (int)l.size()) {} LqVn(int x) : k(x) {} LqVn(const LqVn& o) : k(o.k + 50) {} LqVn(LqVn&& o) : k(o.k) {} operator volatileLqW*() const { return nullptr; } };
inline LqVn mkLqVn() { return LqVn(9); }
struct LqVb { int k; LqVb(std::initializer_list<LqBox<volatile int>*> l) : k(300 + (int)l.size()) {} LqVb(int x) : k(x) {} LqVb(const LqVb& o) : k(o.k + 50) {} LqVb(LqVb&& o) : k(o.k) {} operator LqBox<volatile int>*() const { return nullptr; } };
inline LqVb mkLqVb() { return LqVb(9); }
struct LqVl { int k; LqVl(std::initializer_list<const volatile LqW* const*> l) : k(300 + (int)l.size()) {} LqVl(int x) : k(x) {} LqVl(const LqVl& o) : k(o.k + 50) {} LqVl(LqVl&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
inline LqVl mkLqVl() { return LqVl(9); }
struct LqVx { int k; LqVx(std::initializer_list<volatile LqW**> l) : k(300 + (int)l.size()) {} LqVx(int x) : k(x) {} LqVx(const LqVx& o) : k(o.k + 50) {} LqVx(LqVx&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
inline LqVx mkLqVx() { return LqVx(9); }
// LKTOP: top-level const on the initializer_list element does not affect conversion viability.
struct LqTTop2 { int k; LqTTop2(std::initializer_list<LqW* const* const> l) : k(300 + (int)l.size()) {} LqTTop2(int x) : k(x) {} LqTTop2(const LqTTop2& o) : k(o.k + 50) {} LqTTop2(LqTTop2&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
inline LqTTop2 mkLqTTop2() { return LqTTop2(9); }
struct LqTTop1 { int k; LqTTop1(std::initializer_list<const LqW* const> l) : k(300 + (int)l.size()) {} LqTTop1(int x) : k(x) {} LqTTop1(const LqTTop1& o) : k(o.k + 50) {} LqTTop1(LqTTop1&& o) : k(o.k) {} operator LqW*() const { static LqW w{0}; return &w; } };
inline LqTTop1 mkLqTTop1() { return LqTTop1(9); }
using LqTArray3 = LqW (*)[3];
struct LqTArrId { int k; LqTArrId(std::initializer_list<LqW (*)[3]> l) : k(300 + (int)l.size()) {} LqTArrId(int x) : k(x) {} LqTArrId(const LqTArrId& o) : k(o.k + 50) {} LqTArrId(LqTArrId&& o) : k(o.k) {} operator LqTArray3() const { static LqW a[3]{}; return &a; } };
inline LqTArrId mkLqTArrId() { return LqTArrId(9); }
struct LqTArrCv { int k; LqTArrCv(std::initializer_list<const LqW (*)[3]> l) : k(300 + (int)l.size()) {} LqTArrCv(int x) : k(x) {} LqTArrCv(const LqTArrCv& o) : k(o.k + 50) {} LqTArrCv(LqTArrCv&& o) : k(o.k) {} operator LqTArray3() const { static LqW a[3]{}; return &a; } };
inline LqTArrCv mkLqTArrCv() { return LqTArrCv(9); }
struct LqTArrBad { int k; LqTArrBad(std::initializer_list<LqW (*)[4]> l) : k(300 + (int)l.size()) {} LqTArrBad(int x) : k(x) {} LqTArrBad(const LqTArrBad& o) : k(o.k + 50) {} LqTArrBad(LqTArrBad&& o) : k(o.k) {} operator LqTArray3() const { static LqW a[3]{}; return &a; } };
inline LqTArrBad mkLqTArrBad() { return LqTArrBad(9); }
struct LqTVoidId { int k; LqTVoidId(std::initializer_list<void**> l) : k(300 + (int)l.size()) {} LqTVoidId(int x) : k(x) {} LqTVoidId(const LqTVoidId& o) : k(o.k + 50) {} LqTVoidId(LqTVoidId&& o) : k(o.k) {} operator void**() const { static void* p = nullptr; static void** pp = &p; return pp; } };
inline LqTVoidId mkLqTVoidId() { return LqTVoidId(9); }
struct LqTVoidMidCv { int k; LqTVoidMidCv(std::initializer_list<void* const*> l) : k(300 + (int)l.size()) {} LqTVoidMidCv(int x) : k(x) {} LqTVoidMidCv(const LqTVoidMidCv& o) : k(o.k + 50) {} LqTVoidMidCv(LqTVoidMidCv&& o) : k(o.k) {} operator void**() const { static void* p = nullptr; static void** pp = &p; return pp; } };
inline LqTVoidMidCv mkLqTVoidMidCv() { return LqTVoidMidCv(9); }
struct LqTVoidBaseCvBad { int k; LqTVoidBaseCvBad(std::initializer_list<const void**> l) : k(300 + (int)l.size()) {} LqTVoidBaseCvBad(int x) : k(x) {} LqTVoidBaseCvBad(const LqTVoidBaseCvBad& o) : k(o.k + 50) {} LqTVoidBaseCvBad(LqTVoidBaseCvBad&& o) : k(o.k) {} operator void**() const { static void* p = nullptr; static void** pp = &p; return pp; } };
inline LqTVoidBaseCvBad mkLqTVoidBaseCvBad() { return LqTVoidBaseCvBad(9); }
struct LqTVoidBothCv { int k; LqTVoidBothCv(std::initializer_list<const void* const*> l) : k(300 + (int)l.size()) {} LqTVoidBothCv(int x) : k(x) {} LqTVoidBothCv(const LqTVoidBothCv& o) : k(o.k + 50) {} LqTVoidBothCv(LqTVoidBothCv&& o) : k(o.k) {} operator void**() const { static void* p = nullptr; static void** pp = &p; return pp; } };
inline LqTVoidBothCv mkLqTVoidBothCv() { return LqTVoidBothCv(9); }
struct LqTVoidDrop { int k; LqTVoidDrop(std::initializer_list<void**> l) : k(300 + (int)l.size()) {} LqTVoidDrop(int x) : k(x) {} LqTVoidDrop(const LqTVoidDrop& o) : k(o.k + 50) {} LqTVoidDrop(LqTVoidDrop&& o) : k(o.k) {} operator const void**() const { static const void* p = nullptr; static const void** pp = &p; return pp; } };
inline LqTVoidDrop mkLqTVoidDrop() { return LqTVoidDrop(9); }
struct LqTDerivedVoid { int k; LqTDerivedVoid(std::initializer_list<void* const*> l) : k(300 + (int)l.size()) {} LqTDerivedVoid(int x) : k(x) {} LqTDerivedVoid(const LqTDerivedVoid& o) : k(o.k + 50) {} LqTDerivedVoid(LqTDerivedVoid&& o) : k(o.k) {} operator LqW**() const { static LqW* p = nullptr; static LqW** pp = &p; return pp; } };
inline LqTDerivedVoid mkLqTDerivedVoid() { return LqTDerivedVoid(9); }
using LkTArrayPointer = LqW *(*)[3];
using LkTConstArrayPointer = LqW *const (*)[3];
struct LkArrayPointer { int k; LkArrayPointer(std::initializer_list<LkTArrayPointer> l) : k(300 + (int)l.size()) {} LkArrayPointer(int x) : k(x) {} LkArrayPointer(const LkArrayPointer& o) : k(o.k + 50) {} LkArrayPointer(LkArrayPointer&& o) : k(o.k) {} operator LkTArrayPointer() const { return nullptr; } };
inline LkArrayPointer mkLkArrayPointer() { return LkArrayPointer(9); }
struct LkConstArrayPointer { int k; LkConstArrayPointer(std::initializer_list<LkTConstArrayPointer> l) : k(300 + (int)l.size()) {} LkConstArrayPointer(int x) : k(x) {} LkConstArrayPointer(const LkConstArrayPointer& o) : k(o.k + 50) {} LkConstArrayPointer(LkConstArrayPointer&& o) : k(o.k) {} operator LkTArrayPointer() const { return nullptr; } };
inline LkConstArrayPointer mkLkConstArrayPointer() { return LkConstArrayPointer(9); }
using LkTUnknownArray = LqW (*)[];
struct LkUnknownArray { int k; LkUnknownArray(std::initializer_list<LkTUnknownArray> l) : k(300 + (int)l.size()) {} LkUnknownArray(int x) : k(x) {} LkUnknownArray(const LkUnknownArray& o) : k(o.k + 50) {} LkUnknownArray(LkUnknownArray&& o) : k(o.k) {} operator LqTArray3() const { return nullptr; } };
inline LkUnknownArray mkLkUnknownArray() { return LkUnknownArray(9); }
using LkTFnArray = int (*(*)(int))[3];
struct LkFnArray { int k; LkFnArray(std::initializer_list<LkTFnArray> l) : k(300 + (int)l.size()) {} LkFnArray(int x) : k(x) {} LkFnArray(const LkFnArray& o) : k(o.k + 50) {} LkFnArray(LkFnArray&& o) : k(o.k) {} operator LkTFnArray() const { return nullptr; } };
inline LkFnArray mkLkFnArray() { return LkFnArray(9); }
using LkTUnsafeCv = const LqW* const**;
using LkTTriplePointer = LqW***;
struct LkUnsafeCv { int k; LkUnsafeCv(std::initializer_list<LkTUnsafeCv> l) : k(300 + (int)l.size()) {} LkUnsafeCv(int x) : k(x) {} LkUnsafeCv(const LkUnsafeCv& o) : k(o.k + 50) {} LkUnsafeCv(LkUnsafeCv&& o) : k(o.k) {} operator LkTTriplePointer() const { return nullptr; } };
inline LkUnsafeCv mkLkUnsafeCv() { return LkUnsafeCv(9); }
}
// ANONCTOR: a constructor and a method taking a class from an anonymous namespace by value bind.
namespace {
struct AnonCtorW { int k; };
}
namespace anonctor {
struct AC { int k; AC(AnonCtorW w) : k(100 + w.k) {} int take(AnonCtorW w) const { return 200 + w.k; } };
inline AnonCtorW mkAnonCtorW() { return AnonCtorW{7}; }
}
// ANONLEFT: a reference, a conversion operator, a constructor template and a class-in-anonymous-
// namespace constructor bind anonymous-namespace types (clang-checked values in the legs).
namespace {
struct AnonLeftW { int k; };
struct AnonLeftA { AnonLeftA(int x); int v; };
inline AnonLeftA::AnonLeftA(int x) : v(x + 40) {}
}
namespace anonleft {
inline AnonLeftW mk() { return AnonLeftW{7}; }
inline int fref(const AnonLeftW& w) { return 10 + w.k; }
inline int fmut(AnonLeftW& w) { w.k += 1; return w.k; }
struct R { int v; R(const AnonLeftW& w) : v(20 + w.k) {} };
struct Src { int v; operator AnonLeftW() const { return AnonLeftW{v}; } };
inline int take(AnonLeftW w) { return 30 + w.k; }
struct K { int v; template<class T> K(T t, AnonLeftW w) : v(static_cast<int>(t) + w.k) {} };
}
// ANONLEFT r2: destructors of anonymous-namespace classes run (out-of-line and inline); a conversion
// to a class in a nested anonymous namespace binds.
namespace {
struct AnonLeftE { int k; AnonLeftE(int x); ~AnonLeftE(); };
struct AnonLeftF { int k; AnonLeftF(int x); ~AnonLeftF(); };
int anonLeftFlag = 0;
AnonLeftE::AnonLeftE(int x) : k(x) {}
AnonLeftE::~AnonLeftE() { anonLeftFlag = k; }
AnonLeftF::AnonLeftF(int x) : k(x) {}
inline AnonLeftF::~AnonLeftF() { anonLeftFlag = k + 100; }
}
namespace anonleft {
inline int anonleftFlag() { return anonLeftFlag; }
}
namespace anonleftn {
namespace {
struct NW { int k; };
}
struct NS { int v; NS(int x) : v(x) {} operator NW() const { return NW{v}; } };
inline int ntake(NW w) { return 30 + w.k; }
}
// ANONFN: anonymous free functions and class members must bind to local definitions.
namespace {
struct AnonFnW { int k; };
int anonFnFreeCalls = 0;
inline int anonFnG(int x) { ++anonFnFreeCalls; return x + 1; }
inline int anonFnG(long x) { anonFnFreeCalls += 1000; return (int)x + 100; }
int anonFnH(int x) { anonFnFreeCalls += 10; return x + 2; }
int anonFnHw(const AnonFnW& w) { anonFnFreeCalls += 100; return w.k * 3; }
inline void anonFnResetFreeCalls() { anonFnFreeCalls = 0; }
inline int anonFnFreeCallCount() { return anonFnFreeCalls; }
}
namespace {
struct AnonFnVirtualB { virtual int f() { return 1; } virtual ~AnonFnVirtualB() {} };
struct AnonFnVirtualD : AnonFnVirtualB { int f() override { return 5; } };
struct AnonFnVirtualE { int k; AnonFnVirtualE(int x); ~AnonFnVirtualE(); int get() const; };
int anonFnVirtualFlag = 0;
int anonFnVirtualDtorCount = 0;
AnonFnVirtualE::AnonFnVirtualE(int x) : k(x) {}
AnonFnVirtualE::~AnonFnVirtualE() { anonFnVirtualFlag = k; ++anonFnVirtualDtorCount; }
int AnonFnVirtualE::get() const { return k * 3; }
}
namespace anonfnv {
inline int call(AnonFnVirtualB& b) { return b.f(); }
inline int flag() { return anonFnVirtualFlag; }
inline int dtorCount() { return anonFnVirtualDtorCount; }
}
namespace anonfnret {
namespace {
int anonFnReturnDtorCount = 0;
struct AnonFnReturned {
    int value;
    int get() const { return 40 + value; }
    ~AnonFnReturned() { ++anonFnReturnDtorCount; }
};
}
inline AnonFnReturned make(int value) { return AnonFnReturned{value}; }
inline int dtorCount() { return anonFnReturnDtorCount; }
}
namespace {
int anonFnRefDtorCount = 0;
struct AnonFnRef {
    static int sf(int x) { return x * 2; }
    static int cnt;
    static int sg(int x);
    int m(const AnonFnRef& other) const;
    int k;
    ~AnonFnRef() { ++anonFnRefDtorCount; }
};
int AnonFnRef::cnt = 9;
int AnonFnRef::sg(int x) { return x + cnt; }
int AnonFnRef::m(const AnonFnRef& other) const { return k + other.k; }
inline void anonFnResetRefDtorCount() { anonFnRefDtorCount = 0; }
inline int anonFnRefCount() { return anonFnRefDtorCount; }
}
namespace {
int anonFnBoxDtorCount = 0;
template<class T> struct AnonFnBox {
    T value;
    ~AnonFnBox() { ++anonFnBoxDtorCount; }
};
}
namespace anonfntpl {
inline AnonFnBox<AnonFnW> mk() { return AnonFnBox<AnonFnW>{AnonFnW{4}}; }
inline int f(const AnonFnBox<AnonFnW>& box) { return box.value.k + 1; }
inline int g(AnonFnBox<AnonFnW>& box) { box.value.k += 2; return box.value.k; }
inline void resetDtorCount() { anonFnBoxDtorCount = 0; }
inline int dtorCount() { return anonFnBoxDtorCount; }
}
// ANONNEST: top-level anonymous-namespace classes are requested by dotted type/member use.
namespace {
struct NO3 { struct In { int v = 7; }; };
inline NO3::In anonNestMake() { return NO3::In{9}; }
struct TSD { static int s; };
int TSD::s = 4;
inline int anonNestStaticRead() { return TSD::s; }
inline void anonNestStaticWrite(int value) { TSD::s = value; }
// ANONNEST r2: nested enum constants and a scoped enum of a top-level anonymous-namespace class.
struct NE { enum E { NA = 2, NB = 5 }; enum class SE { SX = 3 }; };
// ANONENUM: named enums directly in an anonymous namespace, in value and argument position.
enum class AnonEnumScoped { AeTx = 8 };
enum AnonEnumUnscoped { AeUb = 5 };
enum { AeUa = 4 };
inline int anonEnumTake(AnonEnumScoped v) { return (int)v; }
inline int anonEnumSwitch(AnonEnumScoped v) { switch (v) { case AnonEnumScoped::AeTx: return 1; default: return 2; } }
}
namespace anonEnumOuter { namespace { enum class AnonEnumNested { AeNx = 6 }; } }
struct AnonNestNamedOuter { struct In { int v = 11; }; };
struct AnonNestNamedTsd { static int s; };
int AnonNestNamedTsd::s = 12;
// ANONVAR: anonymous-namespace variables read, write and take an address from CFlat; the header's
// inline functions reach the same object.
namespace {
int anonVarOnly = 6;
const int anonVarConst = 4;
constexpr int anonVarExpr = 9;
struct AnonVarBox { int k; };
AnonVarBox anonVarBox = {3};
}
namespace anonvar {
inline int readOnly() { return anonVarOnly; }
inline void writeOnly(int v) { anonVarOnly = v; }
inline int* addrOnly() { return &anonVarOnly; }
inline int boxRead() { return anonVarBox.k; }
inline void boxWrite(int v) { anonVarBox.k = v; }
inline int constSum() { return anonVarConst + anonVarExpr; }
}
